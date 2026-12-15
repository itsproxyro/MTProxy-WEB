/* Standalone dashboard for loopback MTProxy and WEB relay statistics. */
#include "mongoose.h"
#include "stats-client-ips.h"
#include "stats-discovery.h"
#include "stats-resources.h"

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <openssl/crypto.h>
#include <pthread.h>
#include <signal.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <wchar.h>

#define KEY_SIZE 43
#define REPORT_LIMIT (2 * 1024 * 1024)
#define REQUEST_LIMIT 8192
#define CLIENT_LIMIT 16
#define HISTORY_HOURS 24
#define SAMPLE_MS 30000

struct discovery_sample {
  struct native_proxy *proxies;
  size_t count;
  bool discovered, listeners_available;
  unsigned char listeners[65536];
};

enum source_id { NATIVE, WEB, RELAY };
static const char *const sources[] = {"native", "web", "relay"};

enum counter {
  PID, ACTIVE, INCOMING, OUTGOING, READY, FAILURES, UPTIME, MEMORY, WORKERS,
  RUNNING, SAMPLED, SUPERVISOR, RX, TX, CLIENTS, SESSIONS, STREAMS,
  STALLED, SPECIAL_LIMIT, SPECIAL, HTTP, STARTED, COUNT
};

static const char *const counter_keys[] = {
  "pid", "active", "incoming", "outgoing", "ready", "connectionFailures",
  "uptime", "memory", "workers", "workersRunning", "workersSampled",
  "supervisorPid", "rxBytes", "txBytes", "clientConnections", "sessions", "streams", "workersStalled"
};

static const char *const proxy_counters[COUNT][3] = {
  [STARTED] = {"start_time"}, [PID] = {"pid"}, [ACTIVE] = {"total_connections", "active_connections"},
  [INCOMING] = {"active_inbound_connections", "inbound_connections"},
  [OUTGOING] = {"total_active_outbound_connections", "active_outbound_connections", "outbound_connections"},
  [READY] = {"total_ready_outbound_connections", "ready_outbound_connections"},
  [FAILURES] = {"total_connect_failures"}, [UPTIME] = {"uptime"}, [MEMORY] = {"vmrss_bytes"},
  [WORKERS] = {"workers"}, [RUNNING] = {"workers_running"}, [SAMPLED] = {"workers_sampled"},
  [SUPERVISOR] = {"supervisor_pid"}, [RX] = {"tcp_readv_bytes"}, [TX] = {"tcp_writev_bytes"},
  [CLIENTS] = {"active_client_connections"}, [STALLED] = {"workers_stalled"}, [SPECIAL] = {"total_special_connections"},
  [SPECIAL_LIMIT] = {"total_max_special_connections"}, [HTTP] = {"http_connections"}
};

static const char *const relay_counters[COUNT][3] = {
  [PID] = {"tproxy_process_id"}, [STARTED] = {"tproxy_process_start_seconds"},
  [FAILURES] = {"tproxy_streams_rejected_total"},
  [SESSIONS] = {"tproxy_sessions_active", "tproxy_sessions_live"},
  [STREAMS] = {"tproxy_streams_active", "tproxy_streams_live"},
  [RX] = {"tproxy_bytes_up_total", "tproxy_bytes_up"},
  [TX] = {"tproxy_bytes_down_total", "tproxy_bytes_down"}
};

struct value {
  uint64_t number;
  unsigned rank;
};

// Baselines live across polls, independent of the order of /proc entries.
struct observation {
  uint64_t pid, supervisor, start, workers, failures, uptime, delta;
  time_t success, last_failure;
  bool baseline, has_delta;
};

struct report {
  uint64_t worker_generation;
  struct mg_connection *connection;
  uint64_t deadline;
  int port, proxy_pid;
  bool relay, finished, ipv6, partial;
  const char *error;
  struct mg_str raw;
  struct value values[COUNT];
};

struct native_instance {
  struct native_proxy proxy;
  struct report *reports;
  size_t count;
  struct report unavailable;
};

struct native_total {
  uint64_t connections;
  size_t reporting, complete;
};

struct history {
  sqlite3_int64 samples, total, peak;
};

static const struct asset_type {
  const char *route, *file, *mime;
} asset_types[] = {
  {"", "index.html", "text/html; charset=utf-8"},
  {"dashboard.css", "dashboard.css", "text/css; charset=utf-8"},
  {"dashboard.js", "dashboard.js", "text/javascript; charset=utf-8"}
};

struct dashboard {
  struct mg_mgr mgr;
  struct report web, relay;
  struct observation web_seen, relay_seen, **native_seen;
  time_t native_success;
  struct native_instance *native;
  size_t native_count;
  const char *native_error;
  struct discovery_sample *discovery, *discovery_job;
  pthread_t discovery_thread;
  atomic_bool discovery_done;
  uint64_t next_discovery, discovery_deadline;
  bool probing_native;
  struct client_ip_sample *client_ips, *client_ips_job;
  pthread_t client_ips_thread;
  atomic_bool client_ips_done;
  uint64_t next_client_ips;
  struct resource_sample *resources, *resource_job;
  pthread_t resource_thread;
  atomic_bool resource_done;
  uint64_t next_resources;
  bool client_ips_failed;
  struct mg_str assets[sizeof(asset_types) / sizeof(*asset_types)];
  struct history history[HISTORY_HOURS][2];
  char key[KEY_SIZE + 1], db_path[PATH_MAX];
  const char *env_path;
  char *json;
  size_t json_len;
  int port, native_port, web_port, relay_port;
  int clients;
  bool native_only, sampling, history_available;
  time_t current_hour;
  uint64_t cache_until, next_history;
};

struct client_request {
  uint64_t deadline;
  bool waiting, head;
};

_Static_assert(sizeof(struct client_request) <= MG_DATA_SIZE, "HTTP client state too large");

static volatile sig_atomic_t stopping;

static void stop_server(int signal_number) {
  (void) signal_number;
  stopping = 1;
}

static bool equal(struct mg_str value, const char *text) {
  return mg_strcmp(value, mg_str(text)) == 0;
}

static struct mg_str trim(struct mg_str value) {
  while (value.len && isspace((unsigned char) value.buf[0])) {
    value.buf++;
    value.len--;
  }
  while (value.len && isspace((unsigned char) value.buf[value.len - 1])) value.len--;
  return value;
}

static bool decimal(struct mg_str text, uint64_t *number) {
  *number = 0;
  if (text.len == 0 || text.len > 20) return false;
  for (size_t i = 0; i < text.len; i++) {
    unsigned digit = (unsigned char) text.buf[i] - '0';
    if (digit > 9 || *number > (UINT64_MAX - digit) / 10) return false;
    *number = *number * 10 + digit;
  }
  return true;
}

static int read_port(struct mg_str value) {
  uint64_t port;
  if (equal(value, "null") || !value.len) return 0;
  return decimal(value, &port) && port > 0 && port <= 65535 ? (int) port : -1;
}

static struct mg_str read_file(const char *dir, const char *name) {
  char path[PATH_MAX];
  int size = snprintf(path, sizeof(path), "%s/%s", dir, name);
  if (size < 0 || (size_t) size >= sizeof(path)) return mg_str_n(NULL, 0);
  return mg_file_read(&mg_fs_posix, path);
}

static bool load_config(struct dashboard *app, const char *config_path, const char *assets) {
  struct mg_str config = mg_file_read(&mg_fs_posix, config_path);
  if (!config.buf) return false;
  app->port = read_port(mg_json_get_tok(config, "$.listen_port"));
  app->native_port = read_port(mg_json_get_tok(config, "$.native_port"));
  app->web_port = read_port(mg_json_get_tok(config, "$.web_port"));
  app->relay_port = read_port(mg_json_get_tok(config, "$.relay_port"));
  mg_json_get_bool(config, "$.standalone_http", &app->native_only);
  free((void *) config.buf);
  if (app->port <= 0 || app->native_port < 0 || app->web_port < 0 || app->relay_port < 0) return false;
  const char *credentials = getenv("CREDENTIALS_DIRECTORY");
  if (!credentials) return false;
  struct mg_str key_file = read_file(credentials, "dashboard.key");
  struct mg_str key = trim(key_file);
  bool valid = key.len == KEY_SIZE;
  for (size_t i = 0; valid && i < key.len; i++) {
    char ch = key.buf[i];
    valid = ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
             (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_');
  }
  if (valid) memcpy(app->key, key.buf, KEY_SIZE);
  free((void *) key_file.buf);
  if (!valid) return false;
  for (size_t i = 0; i < sizeof(asset_types) / sizeof(*asset_types); i++) {
    app->assets[i] = read_file(assets, asset_types[i].file);
    if (!app->assets[i].buf) return false;
  }
  return true;
}

static struct mg_str next_line(struct mg_str *text) {
  const char *newline = memchr(text->buf, '\n', text->len);
  size_t length = newline ? (size_t) (newline - text->buf) : text->len;
  struct mg_str line = mg_str_n(text->buf, length);
  text->buf += length + (newline != NULL);
  text->len -= length + (newline != NULL);
  return line;
}

static int web_port_from_env(const char *path) {
  struct mg_str data = mg_file_read(&mg_fs_posix, path);
  if (!data.buf) return -1;
  int port = 0;
  const char prefix[] = "WEB_STATS_PORT=";
  for (struct mg_str remaining = data; remaining.len;) {
    struct mg_str line = next_line(&remaining);
    size_t offset = sizeof(prefix) - 1;
    if (line.len >= offset && memcmp(line.buf, prefix, offset) == 0) {
      port = read_port(trim(mg_str_n(line.buf + offset, line.len - offset)));
    }
  }
  free((void *) data.buf);
  return port;
}

static bool parse_report(struct report *report, struct mg_str body) {
  const char *const (*names)[3] = report->relay ? relay_counters : proxy_counters;
  struct value *values = report->values;
  for (struct mg_str remaining = body; remaining.len;) {
    struct mg_str line = trim(next_line(&remaining));
    size_t key_len = 0;
    while (key_len < line.len && !isspace((unsigned char) line.buf[key_len])) key_len++;
    if (key_len == line.len || !key_len || line.buf[0] == '#') continue;
    struct mg_str key = mg_str_n(line.buf, key_len);
    uint64_t number;
    if (!decimal(trim(mg_str_n(line.buf + key_len, line.len - key_len)), &number)) continue;
    if (key.len > 11 && !memcmp(key.buf, "worker_", 7) && !memcmp(key.buf + key.len - 4, "_pid", 4)) {
      // Include the slot in the generation, even if a new worker has already
      // accumulated more failures than the old one.
      report->worker_generation = report->worker_generation * 1099511628211ULL + number;
    }
    for (unsigned i = 0; i < COUNT; i++) {
      for (unsigned j = 0; j < 3 && names[i][j]; j++) {
        if ((!values[i].rank || values[i].rank > j + 1) && equal(key, names[i][j])) {
          values[i] = (struct value) {number, j + 1};
          break;
        }
      }
    }
  }
  if (report->relay) return values[SESSIONS].rank || values[STREAMS].rank || values[RX].rank || values[TX].rank;
  report->partial = values[WORKERS].number &&
      (values[RUNNING].number != values[WORKERS].number || values[SAMPLED].number != values[WORKERS].number ||
       values[STALLED].number);
  if (!values[CLIENTS].rank) {
    if (values[WORKERS].number) {
      values[INCOMING].rank = values[RX].rank = values[TX].rank = values[FAILURES].rank = 0;
    }
    if (values[SPECIAL_LIMIT].number && values[SPECIAL].rank) {
      values[CLIENTS] = values[SPECIAL];
    } else if (!values[SPECIAL_LIMIT].number && !values[WORKERS].number &&
               values[INCOMING].rank && values[HTTP].rank) {
      uint64_t inbound = values[INCOMING].number, http = values[HTTP].number;
      values[CLIENTS] = (struct value) {inbound > http ? inbound - http : 0, 1};
    }
  }
  return values[ACTIVE].rank && values[PID].rank;
}

static bool report_from_proxy(const struct report *report, int expected_pid) {
  if (!expected_pid) return true;
  uint64_t pid = report->values[PID].number;
  uint64_t supervisor = report->values[SUPERVISOR].number;
  return pid == (uint64_t) expected_pid || supervisor == (uint64_t) expected_pid ||
         (!supervisor && pid && pid <= INT_MAX && native_proxy_parent((int) pid) == expected_pid);
}

static void probe_event(struct mg_connection *connection, int event, void *data) {
  struct report *report = connection->fn_data;
  if (event == MG_EV_CONNECT) {
    mg_printf(connection, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
              report->relay ? "/metrics" : "/stats", report->ipv6 ? "[::1]" : "127.0.0.1", report->port);
  } else if (event == MG_EV_HTTP_MSG && !report->finished) {
    struct mg_http_message *response = data;
    struct mg_str *length_header = mg_http_get_header(response, "Content-Length");
    uint64_t length;
    report->error = "invalid";
    report->finished = true;
    if (mg_http_status(response) == 200 && response->body.len <= REPORT_LIMIT &&
        (!length_header || (decimal(trim(*length_header), &length) && length == response->body.len)) &&
        parse_report(report, response->body) && report_from_proxy(report, report->proxy_pid)) {
      report->raw = mg_strdup(response->body);
      if (report->raw.buf) report->error = NULL;
    }
    connection->is_closing = 1;
  } else if (event == MG_EV_READ && connection->recv.len > REPORT_LIMIT + REQUEST_LIMIT) {
    report->finished = true;
    report->error = "invalid";
    connection->is_closing = 1;
  } else if (event == MG_EV_CLOSE) {
    report->connection = NULL;
  }
}

static void start_report(struct dashboard *app, struct report *report, int port, int pid,
                         bool relay, bool ipv6, uint64_t now) {
  free((void *) report->raw.buf);
  *report = (struct report) {.port = port, .proxy_pid = pid, .relay = relay, .ipv6 = ipv6, .deadline = now + 1500};
  if (port <= 0) {
    report->error = port < 0 ? "configuration" : "unconfigured";
    return;
  }
  char url[64];
  snprintf(url, sizeof(url), "http://%s:%d", ipv6 ? "[::1]" : "127.0.0.1", port);
  report->error = "offline";
  report->connection = mg_http_connect(&app->mgr, url, probe_event, report);
}

static void free_instance(struct native_instance *instance) {
  for (size_t j = 0; j < instance->count; j++) free((void *) instance->reports[j].raw.buf);
  free(instance->reports);
}

static void clear_native(struct dashboard *app) {
  for (size_t i = 0; i < app->native_count; i++) free_instance(&app->native[i]);
  free(app->native);
  app->native = NULL;
  app->native_count = 0;
}

static unsigned native_probe_families(unsigned port, const unsigned char listeners[65536], bool ranged, int web_port) {
  unsigned families = listeners[port];
  if (!families && !ranged) families = STATS_IPV4;
  // The WEB backend is probed separately on IPv4. A native IPv6 listener can use the same port.
  return (int) port == web_port ? families & ~STATS_IPV4 : families;
}

static void free_discovery(struct discovery_sample *sample) {
  if (!sample) return;
  free(sample->proxies);
  free(sample);
}

static void *run_discovery(void *context) {
  struct dashboard *app = context;
  struct discovery_sample *sample = app->discovery_job;
  sample->discovered = discover_native_proxies(&sample->proxies, &sample->count);
  sample->listeners_available = read_loopback_listeners(sample->listeners);
  atomic_store(&app->discovery_done, true);
  return NULL;
}

static void poll_discovery(struct dashboard *app, uint64_t now) {
  if (app->discovery_job && atomic_load(&app->discovery_done)) {
    pthread_join(app->discovery_thread, NULL);
    free_discovery(app->discovery);
    app->discovery = app->discovery_job;
    app->discovery_job = NULL;
  }
  if (app->discovery_job || now < app->next_discovery) return;
  app->next_discovery = now + SAMPLE_MS;
  app->discovery_job = calloc(1, sizeof(*app->discovery_job));
  if (!app->discovery_job) return;
  atomic_store(&app->discovery_done, false);
  if (pthread_create(&app->discovery_thread, NULL, run_discovery, app)) {
    free_discovery(app->discovery_job);
    app->discovery_job = NULL;
  }
}

static void start_native_reports(struct dashboard *app, int web_port, uint64_t now) {
  clear_native(app);
  const struct discovery_sample *sample = app->discovery;
  const struct native_proxy *proxies = sample ? sample->proxies : NULL;
  size_t count = sample ? sample->count : 0;
  static const unsigned char no_listeners[65536];
  const unsigned char *listeners = sample ? sample->listeners : no_listeners;
  struct native_proxy pinned = {.stats_first = app->native_port, .stats_last = app->native_port};
  if (app->native_port) {
    for (size_t i = 0; i < count; i++) {
      if (proxies[i].stats_first == app->native_port && proxies[i].stats_last == app->native_port) {
        pinned = proxies[i];
        // Retain the supervisor for response verification and the instance title.
        break;
      }
    }
  }
  size_t capacity = app->native_port ? 1 : count;
  app->native_error = sample && sample->discovered ? "no_native" : "discovery";
  if (capacity) app->native = calloc(capacity, sizeof(*app->native));
  if (!app->native) {
    if (capacity) app->native_error = "discovery";
    return;
  }

  for (size_t i = 0; i < capacity; i++) {
    const struct native_proxy *proxy = app->native_port ? &pinned : &proxies[i];
    unsigned first = proxy->stats_first, last = proxy->stats_last;
    if (!app->native_port && first && first == last && (int) first == web_port &&
        !(listeners[first] & STATS_IPV6)) continue;
    struct native_instance *instance = &app->native[app->native_count++];
    instance->proxy = *proxy;
    instance->unavailable.error = "unconfigured";
    if (!first) continue;
    if (app->native_port == web_port && app->native_port && !(listeners[first] & STATS_IPV6)) {
      instance->unavailable.port = app->native_port;
      instance->unavailable.error = "port_conflict";
      continue;
    }
    bool ranged = first != last;
    size_t matches = 0;
    for (unsigned port = first; port <= last; port++) {
      unsigned families = native_probe_families(port, listeners, ranged, web_port);
      matches += !!(families & STATS_IPV4) + !!(families & STATS_IPV6);
    }
    instance->unavailable.error = ranged && (!sample || !sample->listeners_available) ? "discovery" : "offline";
    if (!matches) continue;
    instance->reports = calloc(matches, sizeof(*instance->reports));
    if (!instance->reports) continue;
    for (unsigned port = first; port <= last; port++) {
      unsigned families = native_probe_families(port, listeners, ranged, web_port);
      if (families & STATS_IPV4) {
        start_report(app, &instance->reports[instance->count++], (int) port, proxy->pid, false, false, now);
      }
      if (families & STATS_IPV6) {
        start_report(app, &instance->reports[instance->count++], (int) port, proxy->pid, false, true, now);
      }
    }
  }
}

static void remove_web_instance(struct dashboard *app) {
  if (app->web.error || app->native_port) return;
  size_t kept = 0;
  for (size_t i = 0; i < app->native_count; i++) {
    struct native_instance *instance = &app->native[i];
    if (instance->proxy.pid && report_from_proxy(&app->web, instance->proxy.pid)) {
      free_instance(instance);
    } else {
      app->native[kept++] = *instance;
    }
  }
  app->native_count = kept;
}

static const struct report *native_report(const struct native_instance *instance) {
  const struct report *partial = NULL;
  for (size_t j = 0; j < instance->count; j++) {
    const struct report *report = &instance->reports[j];
    if (report->error) continue;
    if (!report->partial) return report;
    if (!partial || report->values[SAMPLED].number > partial->values[SAMPLED].number) partial = report;
  }
  if (partial) return partial;
  if (instance->count == 1 && instance->proxy.stats_first == instance->proxy.stats_last) {
    return &instance->reports[0];
  }
  return &instance->unavailable;
}

static bool client_count(const struct report *report, uint64_t *count) {
  const struct value *values = report->values;
  if (report->error || !values[CLIENTS].rank || values[CLIENTS].number > INT_MAX ||
      (report->partial && !values[SAMPLED].number)) return false;
  *count = values[CLIENTS].number;
  return true;
}

static struct native_total total_native(const struct dashboard *app) {
  struct native_total total = {0};
  for (size_t i = 0; i < app->native_count; i++) {
    uint64_t count;
    const struct report *report = native_report(&app->native[i]);
    if (client_count(report, &count) && count <= UINT64_MAX - total.connections) {
      total.connections += count;
      total.reporting++;
      total.complete += !report->partial;
    }
  }
  return total;
}

static void *run_client_ips(void *context) {
  struct dashboard *app = context;
  collect_client_ips(app->client_ips_job);
  atomic_store(&app->client_ips_done, true);
  return NULL;
}

static void start_client_ips(struct dashboard *app, uint64_t now) {
  bool ports[UINT16_MAX + 1] = {false};
  size_t count = 0;
  for (size_t i = 0; i < app->native_count; i++) {
    const struct native_proxy *proxy = &app->native[i].proxy;
    for (size_t j = 0; j < proxy->client_port_count; j++) {
      unsigned port = proxy->client_ports[j];
      if (!ports[port]) {
        ports[port] = true;
        count++;
      }
    }
  }
  if (app->client_ips) {
    bool same = app->client_ips->count == count;
    for (size_t i = 0; same && i < count; i++) same = ports[app->client_ips->ports[i].port];
    if (!same) {
      free(app->client_ips);
      app->client_ips = NULL;
      app->next_client_ips = 0;
    }
  }
  if (!count || app->client_ips_job || now < app->next_client_ips) return;
  app->next_client_ips = now + SAMPLE_MS;

  struct client_ip_sample *sample = calloc(1, sizeof(*sample) + count * sizeof(sample->ports[0]));
  if (!sample) return;
  sample->count = count;
  size_t next = 0;
  for (unsigned port = 1; port <= UINT16_MAX; port++) {
    if (ports[port]) sample->ports[next++].port = port;
  }
  app->client_ips_job = sample;
  atomic_store(&app->client_ips_done, false);
  if (pthread_create(&app->client_ips_thread, NULL, run_client_ips, app)) {
    free(app->client_ips_job);
    app->client_ips_job = NULL;
  }
}

static void poll_client_ips(struct dashboard *app) {
  if (app->client_ips_job && atomic_load(&app->client_ips_done)) {
    pthread_join(app->client_ips_thread, NULL);
    app->client_ips_failed = !app->client_ips_job->available;
    if (!app->client_ips || app->client_ips_job->available) {
      free(app->client_ips);
      app->client_ips = app->client_ips_job;
    } else {
      free(app->client_ips_job);
    }
    app->client_ips_job = NULL;
  }
}

static bool resource_target(struct proxy_resources *group, const struct report *report) {
  uint64_t pid = report->values[PID].number, supervisor = report->values[SUPERVISOR].number;
  uint64_t workers = report->values[WORKERS].number;
  if (report->error || !pid || pid > INT_MAX || supervisor > INT_MAX ||
      workers > RESOURCE_MAX_WORKERS || (workers && !supervisor)) return false;
  group->stats.pid = (int) pid;
  group->supervisor.pid = (int) supervisor;
  group->generation = report->worker_generation;
  group->workers = (size_t) workers;
  for (struct mg_str remaining = report->raw; remaining.len;) {
    struct mg_str line = next_line(&remaining);
    if (line.len < 13 || memcmp(line.buf, "worker_", 7)) continue;
    const char *tab = memchr(line.buf, '\t', line.len);
    if (!tab || tab - line.buf < 12 || memcmp(tab - 4, "_pid", 4)) continue;
    uint64_t index, worker;
    size_t after_tab = (size_t) (tab + 1 - line.buf);
    if (decimal(mg_str_n(line.buf + 7, (size_t) (tab - line.buf - 11)), &index) && index < workers &&
        decimal(trim(mg_str_n(tab + 1, line.len - after_tab)), &worker) && worker <= INT_MAX) {
      group->worker[index].pid = (int) worker;
    }
  }
  return true;
}

static void *run_resources(void *context) {
  struct dashboard *app = context;
  collect_resources(app->resource_job);
  atomic_store(&app->resource_done, true);
  return NULL;
}

static void start_resources(struct dashboard *app, uint64_t now) {
  if (app->resource_job || now < app->next_resources) return;
  app->next_resources = now + SAMPLE_MS;
  size_t capacity = app->native_count + 1;
  struct resource_sample *sample = calloc(1, sizeof(*sample) + capacity * sizeof(sample->groups[0]));
  if (!sample) return;
  for (size_t i = 0; i < app->native_count; i++) {
    sample->count += resource_target(&sample->groups[sample->count], native_report(&app->native[i]));
  }
  sample->count += resource_target(&sample->groups[sample->count], &app->web);
  app->resource_job = sample;
  atomic_store(&app->resource_done, false);
  if (pthread_create(&app->resource_thread, NULL, run_resources, app)) {
    free(sample);
    app->resource_job = NULL;
  }
}

static void poll_resources(struct dashboard *app) {
  if (app->resource_job && atomic_load(&app->resource_done)) {
    pthread_join(app->resource_thread, NULL);
    free(app->resources);
    app->resources = app->resource_job;
    app->resource_job = NULL;
  }
}

static void start_sample(struct dashboard *app, uint64_t now) {
  int web_port = app->native_only ? 0 : app->env_path ? web_port_from_env(app->env_path) : app->web_port;
  app->sampling = true;
  app->probing_native = false;
  app->discovery_deadline = now + 2000;
  start_report(app, &app->web, web_port, 0, false, false, now);
  start_report(app, &app->relay, app->native_only ? 0 : app->relay_port, 0, true, false, now);
}

static bool write_sample(sqlite3 *db, uint64_t count, int source, time_t hour) {
  if (count > INT64_MAX) return true;
  sqlite3_stmt *statement = NULL;
  const char *sql = "INSERT INTO hourly_connections VALUES (?, ?, 1, ?, ?) "
                    "ON CONFLICT(hour, source) DO UPDATE SET samples = samples + 1, "
                    "total = hourly_connections.total + excluded.total, peak = MAX(hourly_connections.peak, excluded.peak)";
  bool ok = sqlite3_prepare_v2(db, sql, -1, &statement, NULL) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 1, hour) == SQLITE_OK &&
            sqlite3_bind_text(statement, 2, sources[source], -1, SQLITE_STATIC) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 3, (sqlite3_int64) count) == SQLITE_OK &&
            sqlite3_bind_int64(statement, 4, (sqlite3_int64) count) == SQLITE_OK &&
            sqlite3_step(statement) == SQLITE_DONE;
  sqlite3_finalize(statement);
  return ok;
}

static bool read_history(sqlite3 *db, time_t hour, struct history result[HISTORY_HOURS][2]) {
  sqlite3_stmt *statement = NULL;
  const char *sql = "SELECT hour, source, samples, total, peak FROM hourly_connections WHERE hour BETWEEN ? AND ?";
  int status = SQLITE_ERROR;
  if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) == SQLITE_OK &&
      sqlite3_bind_int64(statement, 1, hour - HISTORY_HOURS + 1) == SQLITE_OK &&
      sqlite3_bind_int64(statement, 2, hour) == SQLITE_OK) {
    while ((status = sqlite3_step(statement)) == SQLITE_ROW) {
      sqlite3_int64 offset = hour - sqlite3_column_int64(statement, 0);
      const unsigned char *source = sqlite3_column_text(statement, 1);
      if (!source || offset < 0 || offset >= HISTORY_HOURS) continue;
      int i = !strcmp((const char *) source, sources[NATIVE]) ? NATIVE : WEB;
      if (strcmp((const char *) source, sources[i])) continue;
      result[offset][i] = (struct history) {
        sqlite3_column_int64(statement, 2), sqlite3_column_int64(statement, 3), sqlite3_column_int64(statement, 4)
      };
    }
  }
  sqlite3_finalize(statement);
  return status == SQLITE_DONE;
}

// Claim each completed UTC slot once, including across service restarts.
// Preserve older hourly rows without guessing their individual sample times.
static bool save_slot(sqlite3 *db, uint64_t count, int source, time_t sampled) {
  sqlite3_stmt *s = NULL;
  const char *sql = "INSERT INTO latest_slot(source,slot) VALUES (?,?) "
                    "ON CONFLICT(source) DO UPDATE SET slot=excluded.slot WHERE slot < excluded.slot";
  bool ok = sqlite3_prepare_v2(db, sql, -1, &s, NULL) == SQLITE_OK &&
            sqlite3_bind_text(s, 1, sources[source], -1, SQLITE_STATIC) == SQLITE_OK &&
            sqlite3_bind_int64(s, 2, sampled / 30) == SQLITE_OK && sqlite3_step(s) == SQLITE_DONE;
  sqlite3_finalize(s);
  return ok && (!sqlite3_changes(db) || write_sample(db, count, source, sampled / 3600));
}

static void save_history(struct dashboard *app, time_t sampled, struct native_total native) {
  time_t hour = sampled / 3600;
  sqlite3 *db = NULL;
  struct history result[HISTORY_HOURS][2] = {0};
  const char *create = "CREATE TABLE IF NOT EXISTS hourly_connections (hour INTEGER NOT NULL, source TEXT NOT NULL, "
                       "samples INTEGER NOT NULL, total INTEGER NOT NULL, peak INTEGER NOT NULL, PRIMARY KEY (hour, source));"
                       "CREATE TABLE IF NOT EXISTS latest_slot(source TEXT PRIMARY KEY, slot INTEGER NOT NULL)";
  char prune[120];
  snprintf(prune, sizeof(prune), "DELETE FROM hourly_connections WHERE hour < %jd", (intmax_t) (hour - HISTORY_HOURS + 1));
  bool ok = sqlite3_open(app->db_path, &db) == SQLITE_OK &&
            sqlite3_busy_timeout(db, 200) == SQLITE_OK &&
            sqlite3_exec(db, create, NULL, NULL, NULL) == SQLITE_OK &&
            sqlite3_exec(db, "BEGIN", NULL, NULL, NULL) == SQLITE_OK;
  if (ok && native.reporting && native.complete == app->native_count) {
    ok = save_slot(db, native.connections, NATIVE, sampled);
  }
  uint64_t web;
  if (ok && !app->web.partial && client_count(&app->web, &web)) ok = save_slot(db, web, WEB, sampled);
  if (ok && sqlite3_exec(db, prune, NULL, NULL, NULL) == SQLITE_OK &&
      read_history(db, hour, result) && sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
    memcpy(app->history, result, sizeof(result));
    app->current_hour = hour;
    app->history_available = true;
  } else {
    app->history_available = false;
    fprintf(stderr, "Could not save dashboard history: %s\n", db ? sqlite3_errmsg(db) : "out of memory");
  }
  sqlite3_close(db);
}

static void utc_time(time_t when, char value[32]) {
  struct tm utc;
  value[0] = '\0';
  if (gmtime_r(&when, &utc)) strftime(value, 32, "%Y-%m-%dT%H:%M:%SZ", &utc);
}

static void write_json_string(FILE *out, struct mg_str text) {
  fputc('"', out);
  for (size_t i = 0; i < text.len;) {
    unsigned char c = text.buf[i];
    if (c < 32 || c == '"' || c == '\\') {
      fprintf(out, "\\u%04x", (unsigned) c);
      i++;
    } else if (c < 128) {
      fputc(c, out);
      i++;
    } else {
      mbstate_t state = {0};
      size_t length = mbrtowc(NULL, text.buf + i, text.len - i, &state);
      if (length == (size_t) -1 || length == (size_t) -2) {
        fputs("\\ufffd", out);
        i++;
      } else {
        fwrite(text.buf + i, 1, length, out);
        i += length;
      }
    }
  }
  fputc('"', out);
}

static void observe(struct observation *o, const struct report *r, time_t now) {
  const struct value *v = r->values;
  o->has_delta = false;
  if (r->error) return;
  if (r->partial) {
    o->baseline = false;
    return;
  }
  bool reset = o->pid != v[PID].number || o->supervisor != v[SUPERVISOR].number ||
               o->start != v[STARTED].number || o->workers != r->worker_generation ||
               o->uptime > v[UPTIME].number || o->failures > v[FAILURES].number;
  if (reset) o->last_failure = 0;
  if (!reset && o->baseline && v[FAILURES].rank) {
    o->delta = v[FAILURES].number - o->failures;
    o->has_delta = true;
    if (o->delta) o->last_failure = now;
  }
  o->success = now;
  o->pid = v[PID].number;
  o->start = v[STARTED].number;
  o->workers = r->worker_generation;
  o->supervisor = v[SUPERVISOR].number;
  o->uptime = v[UPTIME].number;
  o->failures = v[FAILURES].number;
  o->baseline = v[FAILURES].rank != 0;
}

static struct observation *native_observation(struct dashboard *app, const struct native_instance *instance) {
  int port = native_report(instance)->port;
  if (!port && instance->proxy.stats_first == instance->proxy.stats_last) port = instance->proxy.stats_first;
  if (!port || !app->native_seen) return NULL;
  if (!app->native_seen[port]) app->native_seen[port] = calloc(1, sizeof(struct observation));
  return app->native_seen[port];
}

static void write_time(FILE *out, const char *name, time_t t) {
  if (t) {
    char iso[32];
    utc_time(t, iso);
    fprintf(out, "\"%s\":\"%s\",", name, iso);
  }
}

static void write_report(FILE *out, const struct report *report, const struct observation *o,
                         const struct resource_sample *resources) {
  if (o) {
    write_time(out, "lastSuccess", o->success);
    write_time(out, "lastFailureSeen", o->last_failure);
    if (o->has_delta && !report->error) fprintf(out, "\"failureDelta\":%" PRIu64 ",", o->delta);
  }
  if (report->error) {
    fprintf(out, "\"available\":false,\"reason\":\"%s\"", report->error);
    return;
  }
  fprintf(out, "\"available\":true,\"partial\":%s,\"values\":{", report->partial ? "true" : "false");
  bool comma = false;
  for (unsigned j = 0; j < sizeof(counter_keys) / sizeof(*counter_keys); j++) {
    if (report->values[j].rank && !(report->partial && !report->values[SAMPLED].number &&
        ((j <= FAILURES && j != PID) || (j >= RX && j < STALLED)))) {
      fprintf(out, "%s\"%s\":%" PRIu64, comma ? "," : "", counter_keys[j], report->values[j].number);
      comma = true;
    }
  }
  fputs("}", out);
  if (resources && !report->relay) {
    for (size_t i = 0; i < resources->count; i++) {
      const struct proxy_resources *group = &resources->groups[i];
      if ((uint64_t) group->stats.pid == report->values[PID].number &&
          (uint64_t) group->supervisor.pid == report->values[SUPERVISOR].number &&
          group->generation == report->worker_generation && group->workers == report->values[WORKERS].number) {
        fputs(",\"resources\":{", out);
        write_time(out, "sampledAt", resources->sampled_at);
        fprintf(out, "\"stale\":%s,\"processes\":", time(NULL) - resources->sampled_at > 60 ? "true" : "false");
        write_resource_group(out, group);
        fputc('}', out);
        break;
      }
    }
  }
  fputs(",\"raw\":", out);
  write_json_string(out, report->raw);
}

static void write_client_ips(FILE *out, const struct dashboard *app) {
  const struct client_ip_sample *sample = app->client_ips;
  fputs(",\"nativeClientIps\":", out);
  if (!sample) {
    fputs(app->client_ips_job ? "{\"available\":false,\"reason\":\"sampling\"}" : "null", out);
    return;
  }
  if (!sample->available) {
    fputs("{\"available\":false,\"reason\":\"socket_stats\"}", out);
    return;
  }
  char sampled[32];
  utc_time(sample->sampled_at, sampled);
  fprintf(out, "{\"available\":true,\"stale\":%s,\"sampledAt\":\"%s\",\"unique\":%zu,\"twoWay\":%zu,\"ports\":[",
          app->client_ips_failed || time(NULL) - sample->sampled_at > 60 ? "true" : "false",
          sampled, sample->total.unique, sample->total.two_way);
  for (size_t i = 0; i < sample->count; i++) {
    const struct client_ip_port *port = &sample->ports[i];
    fprintf(out, "%s{\"port\":%u,\"unique\":%zu,\"twoWay\":%zu}", i ? "," : "", (unsigned) port->port,
            port->clients.unique, port->clients.two_way);
  }
  fputs("]}", out);
}

static void serialize(struct dashboard *app, time_t sampled, struct native_total native) {
  char *json = NULL;
  size_t length = 0;
  FILE *out = open_memstream(&json, &length);
  if (!out) return;
  char iso[32];
  utc_time(sampled, iso);
  fprintf(out, "{\"sampledAt\":\"%s\",\"nativeOnly\":%s,\"sources\":{\"native\":{",
          iso, app->native_only ? "true" : "false");

  observe(&app->web_seen, &app->web, sampled);
  observe(&app->relay_seen, &app->relay, sampled);
  for (size_t i = 0; i < app->native_count; i++) {
    struct observation *o = native_observation(app, &app->native[i]);
    if (o) observe(o, native_report(&app->native[i]), sampled);
  }
  if (native.reporting && native.complete == app->native_count) app->native_success = sampled;
  if (app->native_count != 1) write_time(out, "lastSuccess", app->native_success);
  if (app->native_count == 1) {
    write_report(out, native_report(&app->native[0]), native_observation(app, &app->native[0]), app->resources);
  } else if (native.reporting) {
    fprintf(out, "\"available\":true,\"partial\":%s,\"values\":{\"clientConnections\":%" PRIu64 "}",
            native.complete == app->native_count ? "false" : "true", native.connections);
  } else {
    fprintf(out, "\"available\":false,\"reason\":\"%s\"", app->native_count ? "offline" : app->native_error);
  }
  fputs("},\"web\":{", out);
  write_report(out, &app->web, &app->web_seen, app->resources);
  fputs("},\"relay\":{", out);
  write_report(out, &app->relay, &app->relay_seen, NULL);
  fprintf(out, "}},\"nativeSummary\":{\"reporting\":%zu,\"complete\":%zu,\"count\":%zu",
          native.reporting, native.complete, app->native_count);
  if (native.reporting) fprintf(out, ",\"clientConnections\":%" PRIu64, native.connections);
  fputs("},\"nativeInstances\":[", out);
  for (size_t i = 0; i < app->native_count; i++) {
    const struct native_instance *instance = &app->native[i];
    const struct report *report = native_report(instance);
    int port = report->port ? report->port :
               instance->proxy.stats_first == instance->proxy.stats_last ? instance->proxy.stats_first : 0;
    int pid = instance->proxy.pid;
    if (!pid && !report->error) {
      uint64_t reported = report->values[SUPERVISOR].number;
      if (!reported) reported = report->values[PID].number;
      if (reported <= INT_MAX) pid = (int) reported;
    }
    fprintf(out, "%s{\"pid\":%d,\"statsPort\":%d,\"clientPorts\":[", i ? "," : "", pid, port);
    for (size_t j = 0; j < instance->proxy.client_port_count; j++) {
      fprintf(out, "%s%u", j ? "," : "", (unsigned) instance->proxy.client_ports[j]);
    }
    fputs("],", out);
    write_report(out, report, native_observation(app, instance), app->resources);
    fputc('}', out);
  }
  fputc(']', out);
  write_client_ips(out, app);
  if (app->resources) {
    fputs(",\"systemResources\":{", out);
    write_time(out, "sampledAt", app->resources->sampled_at);
    fprintf(out, "\"stale\":%s,\"values\":", sampled - app->resources->sampled_at > 60 ? "true" : "false");
    write_resource_system(out, app->resources);
    fputc('}', out);
  }
  fputs(",\"history\":", out);
  if (app->history_available) {
    fputc('[', out);
    for (int i = 0; i < HISTORY_HOURS; i++) {
      utc_time((app->current_hour - i) * 3600, iso);
      fprintf(out, "%s{\"hour\":\"%s\"", i ? "," : "", iso);
      for (unsigned j = NATIVE; j <= WEB; j++) {
        const struct history *value = &app->history[i][j];
        int expected = i ? 120 : (int) (sampled % 3600 / 30 + 1);
        int missing = value->samples < expected ? expected - (int) value->samples : 0;
        fprintf(out, ",\"%sMissing\":%d", sources[j], missing);
        if (value->samples > 0) {
          fprintf(out, ",\"%s\":{\"average\":%.1f,\"peak\":%jd,\"samples\":%jd}", sources[j],
                  (double) value->total / value->samples, (intmax_t) value->peak, (intmax_t) value->samples);
        }
      }
      fputc('}', out);
    }
    fputc(']', out);
  } else {
    fputs("null", out);
  }
  fputc('}', out);
  bool ok = !ferror(out);
  if (fclose(out) != 0 || !ok) {
    free(json);
    return;
  }
  free(app->json);
  app->json = json;
  app->json_len = length;
}

static void reply(struct mg_connection *c, const char *status, const char *mime,
                  struct mg_str body, bool head, const char *location) {
  mg_printf(c, "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %lu\r\n"
               "Cache-Control: no-store\r\nReferrer-Policy: no-referrer\r\n"
               "X-Content-Type-Options: nosniff\r\nX-Robots-Tag: noindex, nofollow, noarchive\r\n"
               "Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; "
               "connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'; base-uri 'none'; form-action 'none'\r\n"
               "Connection: close\r\n",
            status, mime, (unsigned long) body.len);
  if (location) mg_printf(c, "Location: %s\r\n", location);
  mg_send(c, "\r\n", 2);
  if (!head && body.len) mg_send(c, body.buf, body.len);
  c->is_full = c->is_draining = 1;
}

static void reply_data(struct mg_connection *c, struct dashboard *app, bool head) {
  if (app->json) {
    reply(c, "200 OK", "application/json; charset=utf-8", mg_str_n(app->json, app->json_len), head, NULL);
  } else {
    reply(c, "503 Service Unavailable", "text/plain", mg_str("Statistics unavailable\n"), head, NULL);
  }
}

static void serve(struct mg_connection *c, const struct mg_http_message *request, struct client_request *state) {
  struct dashboard *app = c->fn_data;
  const char prefix[] = "/stats/";
  size_t key_end = sizeof(prefix) - 1 + KEY_SIZE;
  struct mg_str uri = request->uri;
  state->head = equal(request->method, "HEAD");
  if (!state->head && !equal(request->method, "GET")) {
    reply(c, "405 Method Not Allowed", "text/plain", mg_str("Method not allowed\n"), false, NULL);
  } else if (request->query.len || uri.len < key_end || memcmp(uri.buf, prefix, sizeof(prefix) - 1) ||
             CRYPTO_memcmp(uri.buf + sizeof(prefix) - 1, app->key, KEY_SIZE) ||
             (uri.len > key_end && uri.buf[key_end] != '/')) {
    reply(c, "404 Not Found", "text/plain", mg_str("Not found\n"), state->head, NULL);
  } else if (uri.len == key_end) {
    char location[sizeof(prefix) + KEY_SIZE + 1];
    snprintf(location, sizeof(location), "%s%s/", prefix, app->key);
    reply(c, "308 Permanent Redirect", "text/plain", mg_str(""), state->head, location);
  } else {
    struct mg_str route = mg_str_n(uri.buf + key_end + 1, uri.len - key_end - 1);
    if (equal(route, "data.json")) {
      uint64_t now = mg_millis();
      if (app->json && now < app->cache_until) {
        reply_data(c, app, state->head);
      } else {
        state->waiting = true;
        if (!app->sampling) start_sample(app, now);
      }
      return;
    }
    for (size_t i = 0; i < sizeof(asset_types) / sizeof(*asset_types); i++) {
      if (equal(route, asset_types[i].route)) {
        reply(c, "200 OK", asset_types[i].mime, app->assets[i], state->head, NULL);
        return;
      }
    }
    reply(c, "404 Not Found", "text/plain", mg_str("Not found\n"), state->head, NULL);
  }
}

static void client_event(struct mg_connection *c, int event, void *data) {
  (void) data;
  if (!c->is_accepted) return;
  struct dashboard *app = c->fn_data;
  struct client_request state;
  memcpy(&state, c->data, sizeof(state));
  if (event == MG_EV_ACCEPT) {
    if (++app->clients > CLIENT_LIMIT) c->is_closing = 1;
    state = (struct client_request) {.deadline = mg_millis() + 5000};
  } else if (event == MG_EV_READ && !c->is_full) {
    struct mg_http_message request;
    int parsed = c->recv.len > REQUEST_LIMIT ? -1 : mg_http_parse((char *) c->recv.buf, c->recv.len, &request);
    if (parsed < 0) {
      c->is_closing = 1;
    } else if (parsed > 0) {
      c->is_full = 1;
      serve(c, &request, &state);
    }
  } else if (event == MG_EV_POLL && mg_millis() >= state.deadline) {
    c->is_closing = 1;
  } else if (event == MG_EV_CLOSE) {
    app->clients--;
  }
  memcpy(c->data, &state, sizeof(state));
}

static bool report_pending(struct report *report, uint64_t now) {
  if (!report->connection) return false;
  if (now >= report->deadline) {
    report->finished = true;
    report->connection->is_closing = 1;
  }
  return true;
}

static void poll_stats(struct dashboard *app) {
  uint64_t now = mg_millis();
  poll_discovery(app, now);
  poll_client_ips(app);
  poll_resources(app);
  if (!app->sampling && *app->db_path && now >= app->next_history) start_sample(app, now);
  if (!app->sampling) return;
  if (!app->probing_native) {
    if (!app->discovery && app->discovery_job && now < app->discovery_deadline) return;
    start_native_reports(app, app->web.port, now);
    app->probing_native = true;
  }
  bool pending = report_pending(&app->web, now);
  pending |= report_pending(&app->relay, now);
  for (size_t i = 0; i < app->native_count; i++) {
    struct native_instance *instance = &app->native[i];
    for (size_t j = 0; j < instance->count; j++) pending |= report_pending(&instance->reports[j], now);
  }
  if (pending) return;

  remove_web_instance(app);
  start_client_ips(app, now);
  start_resources(app, now);
  struct native_total native = total_native(app);
  time_t sampled = time(NULL);
  if (*app->db_path && now >= app->next_history) {
    save_history(app, sampled, native);
    app->next_history = now + SAMPLE_MS - (uint64_t) (sampled % 30) * 1000;
  }
  serialize(app, sampled, native);
  app->sampling = false;
  app->cache_until = now + 2000;
  for (struct mg_connection *c = app->mgr.conns; c; c = c->next) {
    if (!c->is_accepted || c->is_closing || c->is_draining) continue;
    struct client_request state;
    memcpy(&state, c->data, sizeof(state));
    if (state.waiting) reply_data(c, app, state.head);
  }
}

int main(int argc, char **argv) {
  const char *config = NULL, *assets = NULL;
  struct dashboard app = {0};
  atomic_init(&app.discovery_done, false);
  atomic_init(&app.client_ips_done, false);
  atomic_init(&app.resource_done, false);
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--config")) config = argv[i + 1];
    else if (!strcmp(argv[i], "--assets")) assets = argv[i + 1];
    else if (!strcmp(argv[i], "--backend-env")) app.env_path = argv[i + 1];
    else return EXIT_FAILURE;
  }
  if (!config || !assets || argc % 2 == 0 || !load_config(&app, config, assets)) {
    fprintf(stderr, "Cannot load the dashboard configuration, credential or assets.\n");
    return EXIT_FAILURE;
  }
  const char *state = getenv("STATE_DIRECTORY");
  if (state) {
    int size = snprintf(app.db_path, sizeof(app.db_path), "%s/connections.sqlite3", state);
    if (size < 0 || (size_t) size >= sizeof(app.db_path)) return EXIT_FAILURE;
  }
  setlocale(LC_CTYPE, "C.UTF-8");
  signal(SIGTERM, stop_server);
  signal(SIGINT, stop_server);
  signal(SIGPIPE, SIG_IGN);
  app.native_seen = calloc(65536, sizeof(*app.native_seen));
  mg_mgr_init(&app.mgr);
  char address[64];
  snprintf(address, sizeof(address), "http://%s:%d", app.native_only ? "0.0.0.0" : "127.0.0.1", app.port);
  bool listening = mg_listen(&app.mgr, address, client_event, &app) != NULL;
  if (!listening) fprintf(stderr, "Could not listen on dashboard port %d.\n", app.port);
  while (listening && !stopping) {
    poll_stats(&app);
    mg_mgr_poll(&app.mgr, 100);
  }
  mg_mgr_free(&app.mgr);
  if (app.discovery_job) pthread_join(app.discovery_thread, NULL);
  free_discovery(app.discovery_job);
  free_discovery(app.discovery);
  if (app.client_ips_job) pthread_join(app.client_ips_thread, NULL);
  if (app.resource_job) pthread_join(app.resource_thread, NULL);
  free(app.resource_job);
  free(app.resources);
  free(app.client_ips_job);
  free(app.client_ips);
  clear_native(&app);
  free((void *) app.web.raw.buf);
  free((void *) app.relay.raw.buf);
  for (size_t i = 0; i < sizeof(asset_types) / sizeof(*asset_types); i++) free((void *) app.assets[i].buf);
  if (app.native_seen) for (size_t i = 0; i < 65536; i++) free(app.native_seen[i]);
  free(app.native_seen);
  free(app.json);
  return listening ? EXIT_SUCCESS : EXIT_FAILURE;
}

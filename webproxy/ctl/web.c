#include "ctl.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netdb.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sys/file.h>
#include <time.h>

static const char *units[] = {BACKEND, RELAY, REFRESH, TIMER, NULL};
static const char *programs[] = {"mtproto-proxy", "tproxy-server", "webproxyctl", NULL};
static const char *themes[] = {"stillwater", "formline", "signal-room", "privacy"};
static char *address(int port) { return fmt("127.0.0.1:%d", port); }
static long long clock_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}
static long metric(const char *body, const char *key) {
  size_t n = strlen(key);
  for (const char *line = body; line && *line;) {
    if (!strncmp(line, key, n) && line[n] == '\t') {
      char *end;
      long value = strtol(line + n + 1, &end, 10);
      if (end != line + n + 1 && (*end == '\n' || !*end))
        return value;
    }
    line = strchr(line, '\n');
    if (line)
      line++;
  }
  return -1;
}
void ready(void) {
  Json *cfg = json(CONFIG);
  int port = port_number(setting("WEB_BACKEND_PORT"));
  int admin = local_port(field(cfg, "admin_listen"));
  int stats_port = port_number(setting("WEB_STATS_PORT"));
  char *tag = setting("WEB_PROXY_TAG");
  const char *url = fmt("http://127.0.0.1:%d/readyz", admin);
  const char *backend = fmt("http://127.0.0.1:%d/stats", stats_port);
  struct sockaddr_in addr = {
      .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(port)};
  int workers = json_object_get_int(get(cfg, "workers"));
  bool full_cluster = workers > 1 && !same(opt.action, "check");
  long long end = clock_ms() + 20000;
  do {
    checkpoint();
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval tv = {.tv_sec = 1};
    if (fd >= 0)
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    bool ok = fd >= 0 && !connect(fd, (void *)&addr, sizeof(addr));
    if (fd >= 0)
      close(fd);
    char *r = ok ? fetch(url, 1) : NULL, *s = r ? fetch(backend, 1) : NULL;
    ok = s && metric(s, "total_connections") >= 0 && metric(s, "total_ready_targets") > 0 &&
         metric(s, "total_ready_outbound_connections") > 0 && (!tag || metric(s, "proxy_tag_set") == !!*tag);
    if (ok && full_cluster) {
      char *report = fetch(fmt("http://127.0.0.1:%d/metrics", admin), 1);
      const char *line = report ? strstr(report, "tproxy_workers_ready ") : NULL;
      ok = line && atoi(line + sizeof("tproxy_workers_ready ") - 1) == workers;
      free(report);
    }
    free(s);
    free(r);
    if (ok)
      return;
    usleep(250000);
  } while (clock_ms() < end);
  fail("Relay, backend or upstream RPC readiness failed. Check the service logs.");
}
static void https(Json *cfg, int seconds) {
  const char *domain = field(cfg, "public_hostname");
  char *url = fmt("https://%s/", domain);
  const char *index =
      get(cfg, "public_dir") ? read_text(fmt("%s/index.html", field(cfg, "public_dir"))) : NULL;
  long long end = clock_ms() + seconds * 1000;
  do {
    checkpoint();
    int left = (int)((end - clock_ms() + 999) / 1000);
    char *page = fetch(url, left > 6 ? 6 : left < 1 ? 1 : left);
    if (page && (!index || same(page, index))) {
      info(fmt("HTTPS ready at %s", url));
      return;
    }
    free(page);
    usleep(500000);
  } while (clock_ms() < end);
  fail("HTTPS is not ready at %s. Check DNS, the website and Caddy logs, then rerun start.", url);
}
static void validate_pair(const char *dir, const char *binary) {
  run("timeout", "10", binary, "--check-config", "--aes-pwd", fmt("%s/proxy-secret", dir),
      fmt("%s/proxy-multi.conf", dir));
}
static char *bundle(const char *dir) {
  size_t n;
  char *key = read_file(fmt("%s/proxy-secret", dir), &n);
  require(n >= 32 && n <= 256, "Unexpected upstream key length.");
  unsigned char encoded[345];
  EVP_EncodeBlock(encoded, (unsigned char *)key, n);
  char *routes = read_text(fmt("%s/proxy-multi.conf", dir));
  require(*routes && strlen(routes) < 1048000, "Invalid routes size.");
  return fmt("%s\n%s", encoded, routes);
}
static void download(const char *dir) {
  const char *names[] = {"proxy-secret", "proxy-multi.conf"};
  const char *urls[] = {"https://core.telegram.org/getProxySecret",
                        "https://core.telegram.org/getProxyConfig"};
  for (int i = 0; i < 2; i++) {
    char *path = fmt("%s/%s", dir, names[i]);
    char *tmp = temporary(path, "", 0, 0600);
    int rc = status("curl", "-q", "-fsSL", "--retry", "2", "--connect-timeout", "8", "--max-time", "25",
                    "--max-filesize", "1048576", "--proto", "=https", "--proto-redir", "=https", "--output",
                    tmp, urls[i]);
    if (rc) {
      unlink(tmp);
      fail("Telegram download failed.");
    }
    size_t n;
    char *bytes = read_file(tmp, &n);
    unlink(tmp);
    put(path, bytes, n, 0400);
  }
}
// Only STAGING is written file by file. Both activation steps exchange
// complete directories on the same filesystem. The marker travels with
// the new pair and is removed only after the readiness check at commit.
void recover_refresh(void) {
  bool activated = exists(CURRENT "/.pending");
  if (!activated && !exists(PREVIOUS "/.pending"))
    return;
  info("Recovering an interrupted Telegram refresh.");
  const char *marker = activated ? CURRENT "/.pending" : PREVIOUS "/.pending";
  private_file(marker);
  bool restart = same(read_text(marker), "active");
  if (activated) {
    validate_pair(PREVIOUS, APP "/bin/mtproto-proxy");
    syscheck(!renameat2(AT_FDCWD, CURRENT, AT_FDCWD, PREVIOUS, RENAME_EXCHANGE),
             "Recover Telegram credentials");
    sync_parent(CURRENT);
  }
  // Keep the marker visible until the restored service passes readiness.
  // A second interruption can then safely repeat this part of recovery.
  if (restart) {
    run("systemctl", "restart", BACKEND);
    ready();
  }
  syscheck(!renameat2(AT_FDCWD, STAGING, AT_FDCWD, PREVIOUS, RENAME_EXCHANGE), "Recover rollback pair");
  sync_parent(PREVIOUS);
  info("Restored the previous Telegram pair.");
  if (same(opt.action, "refresh") || same(opt.action, "rollback")) {
    commit();
    exit(0);
  }
}

static void pair_directory(const char *dir) {
  directory(dir, 0700);
  struct stat st;
  syscheck(!stat(dir, &st), dir);
  require(!(st.st_mode & 077), "Telegram pair directories must be private.");
}

static void refresh(bool rollback) {
  private_file(CURRENT "/proxy-secret");
  require(exists(CURRENT "/bundle") && strstr(read_text(UNIT BACKEND), "LoadCredential=telegram.bundle:"),
          "Run upgrade before using the C refresh command.");
  pair_directory(CURRENT);
  pair_directory(PREVIOUS);
  pair_directory(STAGING);
  require(same(bundle(CURRENT), read_text(CURRENT "/bundle")),
          "Current Telegram bundle is inconsistent. Run upgrade.");
  if (rollback) {
    require(exists(PREVIOUS "/bundle") && same(bundle(PREVIOUS), read_text(PREVIOUS "/bundle")),
            "No consistent rollback pair is available.");
    copy_file(PREVIOUS "/proxy-secret", STAGING "/proxy-secret", 0400);
    copy_file(PREVIOUS "/proxy-multi.conf", STAGING "/proxy-multi.conf", 0400);
  } else
    download(STAGING);
  validate_pair(STAGING, APP "/bin/mtproto-proxy");
  char *data = bundle(STAGING);
  if (same(data, read_text(CURRENT "/bundle"))) {
    info("Telegram credentials unchanged.");
    return;
  }
  write_text(STAGING "/bundle", data, 0400);
  bool running = active(BACKEND);
  write_text(STAGING "/.pending", running ? "active" : "inactive", 0400);
  exchange_pairs();
  if (running) {
    manage(BACKEND, "restart", false);
    ready();
  }
  commit();
  info(running ? "Telegram pair loaded and verified." : "Telegram pair staged for the stopped backend.");
}
static void validate_relay(Json *config, Json *profiles, const char *binary) {
  Json *candidate = NULL;
  require(!json_object_deep_copy(config, &candidate, NULL), "Cannot copy relay settings.");
  setstr(candidate, "token_key_file", ETC "/token.key");
  const char *a = encode(candidate), *b = encode(profiles);
  char *c = temporary(CONFIG, a, strlen(a), 0600), *p = temporary(PROFILES, b, strlen(b), 0600);
  int rc = status(binary, "-check", "-config", c, "-profiles-file", p);
  unlink(c);
  unlink(p);
  require(!rc, "Relay configuration validation failed.");
}
static Json *profile_list(Json *profiles) {
  Json *list = get(profiles, "profiles");
  require(json_object_is_type(list, json_type_array), "Missing profiles.");
  return list;
}
static char *client_secret(void) {
  private_file(ETC "/client-secret");
  char *key = read_text(ETC "/client-secret");
  if (strlen(key) == 33 && key[32] == '\n')
    key[32] = 0;
  require(strlen(key) == 32 && strspn(key, "0123456789abcdef") == 32, "Invalid backend secret.");
  return key;
}
static Json *find_profile(Json *profiles, const char *key, bool dd) {
  unsigned char expected[17], actual[17];
  require(web_secret(key, expected) == 16, "Invalid backend secret.");
  Json *list = profile_list(profiles);
  char *endpoint = address(port_number(setting("WEB_BACKEND_PORT")));
  for (size_t i = 0; i < json_object_array_length(list); i++) {
    Json *entry = json_object_array_get_idx(list, i);
    size_t n = web_secret(field(entry, "secret"), actual);
    require(n, "Invalid profile secret.");
    if (n == 16u + dd && !memcmp(actual + dd, expected, 16) && same(field(entry, "backend"), endpoint))
      return entry;
  }
  return NULL;
}
static void profiles_update(Json *profiles, int port) {
  const char *key = client_secret();
  Json *plain = find_profile(profiles, key, false), *dd = find_profile(profiles, key, true);
  require(plain, "Existing plain profile does not match the backend.");
  if (opt.dd && !dd) {
    require(!json_object_deep_copy(plain, &dd, NULL), "Cannot create dd profile.");
    setstr(dd, "name", "default-dd");
    setstr(dd, "secret", fmt("dd%s", key));
    json_object_array_add(profile_list(profiles), dd);
  }
  if (opt.carrier) {
    setstr(plain, "carrier_mode", opt.carrier);
    if (dd)
      setstr(dd, "carrier_mode", opt.carrier);
  }
  if (port) {
    Json *list = profile_list(profiles);
    for (size_t i = 0; i < json_object_array_length(list); i++) {
      Json *entry = json_object_array_get_idx(list, i);
      if (same(field(entry, "backend"), field(plain, "backend")))
        setstr(entry, "backend_stats", address(port));
    }
  }
}
static void links(bool dd) {
  private_file(PROFILES);
  char *key = client_secret();
  require(find_profile(json(PROFILES), key, dd), "Profile disabled. Use upgrade --enable-dd to add dd.");
  Json *cfg = json(CONFIG);
  const char *domain = field(cfg, "public_hostname");
  const char *path = get(cfg, "base_path") ? field(cfg, "base_path") : "";
  char *query;
  if (*path) {
    unsigned char marked[18] = {0x70};
    size_t n = web_secret(dd ? fmt("dd%s", key) : key, marked + 1);
    char encoded[25], suffix[3 * 129 + 1];
    size_t j = 0;
    require(n && strlen(path) <= 128, "Invalid base path or secret.");
    base64url(marked, n + 1, encoded);
    for (const char *c = fmt("/%s", path); *c; ++c) {
      if (*c == '/') { memcpy(suffix + j, "%2F", 3); j += 3; }
      else suffix[j++] = *c;
    }
    suffix[j] = 0;
    query = fmt("server=%s%s&secret=%s", domain, suffix, encoded);
  } else query = fmt("server=%s&secret=%s%s", domain, dd ? "dd" : "", key);
  printf("tg://webproxy?%s\nhttps://t.me/webproxy?%s\n", query, query);
}
static int choose_port(int current) {
  if (current && (!opt.stats || opt.stats == current))
    return current;
  int origin = opt.upstream ? atoi(opt.upstream + 17) : 0;
  for (int i = 0; i < (opt.stats ? 1 : 2); i++) {
    int port = opt.stats ? opt.stats : i ? 18888 : 8888;
    if (port != opt.ports[0] && port != opt.ports[1] && port != opt.ports[2] && port != origin &&
        free_port(port, false))
      return port;
  }
  fail("Select a free loopback port with --stats-port.");
}
static void build_lock(void) {
  require(exists(fmt("%s/build/.lock", source)),
          "Run bash webproxy/build.sh and use the checkout controller.");
  lock_file(fmt("%s/build/.lock", source), LOCK_SH);
}
static void programs_install(void) {
  package_dashboard(APP);
  for (int i = 0; programs[i]; i++)
    copy_file(fmt("%s/build/%s", source, programs[i]), fmt(APP "/bin/%s", programs[i]), 0755);
  copy_file(fmt("%s/run-backend.sh", source), APP "/bin/run-backend.sh", 0755);
}
static void site_copy(const char *from, const char *to) {
  DIR *dir = opendir(from);
  syscheck(dir, from);
  directory(to, 0755);
  struct dirent *e;
  for (;;) {
    errno = 0;
    e = readdir(dir);
    if (!e) {
      syscheck(!errno, from);
      break;
    }
    if (*e->d_name == '.')
      continue;
    char *s = fmt("%s/%s", from, e->d_name), *d = fmt("%s/%s", to, e->d_name);
    struct stat st;
    syscheck(!lstat(s, &st), s);
    if (S_ISDIR(st.st_mode))
      site_copy(s, d);
    else {
      require(S_ISREG(st.st_mode), "Unsupported public site entry: %s", s);
      copy_file(s, d, 0644);
    }
  }
  closedir(dir);
}
static void site(Json *cfg, bool fresh) {
  if (opt.upstream) {
    setstr(cfg, "public_upstream", opt.upstream);
    return;
  }
  const char *from = opt.theme ? fmt("%s/sites/%s", source, opt.theme) : opt.site;
  char *real = realpath(from, NULL);
  syscheck(real, from);
  const char *dest = fresh ? APP "/site" : fmt(APP "/themes/%s-%s", opt.theme, random_key(12));
  require(!same(real, "/") && strncmp(fmt("%s/", dest), fmt("%s/", real), strlen(real) + 1) &&
              exists(fmt("%s/index.html", real)),
          "Invalid or recursive site directory.");
  if (!fresh)
    directory(APP "/themes", 0755);
  site_copy(real, dest);
  json_object_object_del(cfg, "public_upstream");
  setstr(cfg, "public_dir", dest);
}
static void fresh_paths(void) {
  require(!exists(ETC) && !exists(APP), "Existing WEB files. Inspect the installation or use upgrade.");
  for (int i = 0; units[i]; i++)
    require(!exists(fmt(UNIT "%s", units[i])), "Unit already installed: %s", units[i]);
}
static bool running_image(const char *unit, const char *binary) {
  char *pid = output("systemctl", "show", unit, "-p", "MainPID", "--value");
  struct stat expected, actual;
  return *pid && !same(pid, "0") && strspn(pid, "0123456789") == strlen(pid) &&
         !stat(binary, &expected) && !stat(fmt("/proc/%s/exe", pid), &actual) &&
         expected.st_dev == actual.st_dev && expected.st_ino == actual.st_ino;
}
static void verify_images(void) {
  require(running_image(RELAY, APP "/bin/tproxy-server") &&
          running_image(BACKEND, APP "/bin/mtproto-proxy"),
          "MainPID does not run the installed relay or backend.");
  info("Verified running relay and backend executables.");
}
static void activate(void) {
  if (changed(UNIT BACKEND) || changed(UNIT RELAY) || changed(UNIT DASH) || changed(UNIT REFRESH))
    reload_units();
  bool backend = changed(UNIT BACKEND) || changed(ENV) || changed(CURRENT "/bundle") ||
                 changed(APP "/bin/run-backend.sh") || !running_image(BACKEND, APP "/bin/mtproto-proxy");
  bool relay = changed(UNIT RELAY) || changed(CONFIG) || changed(PROFILES) ||
               !running_image(RELAY, APP "/bin/tproxy-server");
  if (backend) manage(BACKEND, "restart", false);
  if (relay) manage(RELAY, "restart", false);
  ready();
  verify_images();
  if (exists(ETC "/dashboard.json") && active(DASH)) {
    if (changed(UNIT DASH) || changed(ETC "/dashboard.json") ||
        changed(APP "/stats/index.html") || changed(APP "/stats/dashboard.js") ||
        changed(APP "/stats/dashboard.css") || !running_image(DASH, APP "/bin/mtproxy-stats"))
      manage(DASH, "restart", false);
    dashboard_ready(ETC);
    require(running_image(DASH, APP "/bin/mtproxy-stats"), "Dashboard image mismatch.");
  }
}
#define WORKERS_BEGIN "    # BEGIN MTProxy relay workers\n"
#define WORKERS_END "    # END MTProxy relay workers\n"

static int worker_count(Json *cfg) {
  Json *value = get(cfg, "workers");
  if (!value) return 1;
  require(json_object_is_type(value, json_type_int), "Invalid relay worker count.");
  int64_t count = json_object_get_int64(value);
  require(count >= 1 && count <= MAX_RELAY_WORKERS, "Invalid relay worker count.");
  return (int)count;
}

static void cluster_config(Json *cfg) {
  if (opt.workers) json_object_object_add(cfg, "workers", json_object_new_int(opt.workers));
  if (opt.worker_port) json_object_object_add(cfg, "worker_port", json_object_new_int(opt.worker_port));
  if (opt.max_sessions) json_object_object_add(cfg, "max_sessions", json_object_new_int(opt.max_sessions));
  if (opt.backend_port_start >= 0) {
    if (opt.backend_port_start) {
      json_object_object_add(cfg, "backend_port_start", json_object_new_int(opt.backend_port_start));
      json_object_object_add(cfg, "backend_base", json_object_new_int(opt.ports[2]));
    } else {
      json_object_object_del(cfg, "backend_port_start");
      json_object_object_del(cfg, "backend_base");
    }
  }
}

static const char *worker_routes(Json *cfg) {
  int count = worker_count(cfg);
  if (count == 1) return "";
  int first = get(cfg, "worker_port") ? json_object_get_int(get(cfg, "worker_port")) : DEFAULT_WORKER_PORT;
  const char *bridge = "    @mtproxy_bridge query bridge=*\n"
                       "    handle @mtproxy_bridge {\n"
                       "        reverse_proxy";
  int version = caddy_version();
  const char *delay = version >= 208 ? "            stream_close_delay 5m\n" : "";
  const char *routes = WORKERS_BEGIN;
  for (int i = 0; i < count; ++i) {
    int port = i ? first + i - 1 : opt.ports[0];
    routes = fmt("%s    handle_path " WORKER_PREFIX "%d/* {\n"
                 "        reverse_proxy 127.0.0.1:%d {\n"
                 "%s"
                 "            transport http {\n"
                 "                response_header_timeout 40s\n"
                 "            }\n"
                 "        }\n"
                 "    }\n", routes, i, port, delay);
    bridge = fmt("%s 127.0.0.1:%d", bridge, port);
  }
  return fmt("%s%s {\n"
             "            lb_policy round_robin\n"
             "            lb_try_duration 1s\n"
             "            fail_duration 5s\n"
             "            transport http {\n"
             "                dial_timeout 500ms\n"
             "                response_header_timeout 40s\n"
             "            }\n"
             "        }\n"
             "    }\n" WORKERS_END, routes, bridge);
}

static void update_worker_routes(Json *cfg) {
  char *text = read_text(FRAGMENT);
  char *start = strstr(text, WORKERS_BEGIN);
  if (start) {
    char *end = strstr(start + strlen(WORKERS_BEGIN), WORKERS_END);
    require(end && !strstr(end, WORKERS_BEGIN), "Incomplete Caddy worker routes.");
    memmove(start, end + strlen(WORKERS_END), strlen(end + strlen(WORKERS_END)) + 1);
  } else if (worker_count(cfg) == 1) {
    return;
  }
  char *anchor = fmt("    reverse_proxy 127.0.0.1:%d {\n", opt.ports[0]);
  // Match complete lines. Worker and dashboard handlers also use reverse_proxy.
  char *pos = strstr(text, fmt("\n%s", anchor));
  require(pos && !strstr(pos + 1, fmt("\n%s", anchor)), "Expected one managed Caddy relay block.");
  ++pos;
  write_text(FRAGMENT, fmt("%.*s%s%s", (int)(pos - text), text, worker_routes(cfg), pos), 0);
}

static void install(void) {
  fresh_paths();
  build_lock();
  run("systemctl", "show", "--property=Version", "--value");
  opt.live = realpath(opt.live, NULL);
  syscheck(opt.live, "Active Caddyfile");
  const char *original = read_text(opt.live);
  require(!strstr(original, IMPORT), "The WEB import already exists.");
  for (int i = 0; i < 3; i++) {
    require(free_port(opt.ports[i], false) && (!opt.upstream || atoi(opt.upstream + 17) != opt.ports[i]),
            "Port conflict on %d.", opt.ports[i]);
    for (int j = 0; j < i; j++)
      require(opt.ports[i] != opt.ports[j], "Duplicate listener port.");
  }
  int stats_port = choose_port(0);
  directory(ETC, 0755);
  directory(CURRENT, 0700);
  download(CURRENT);
  validate_pair(CURRENT, fmt("%s/build/mtproto-proxy", source));
  write_text(CURRENT "/bundle", bundle(CURRENT), 0400);
  directory(APP, 0755);
  programs_install();
  Json *cfg = json_object_new_object();
  setstr(cfg, "public_hostname", opt.domain);
  setstr(cfg, "listen", address(opt.ports[0]));
  setstr(cfg, "admin_listen", address(opt.ports[1]));
  setstr(cfg, "token_key_file", "/run/credentials/" RELAY "/token.key");
  setstr(cfg, "profiles_file", "/run/credentials/" RELAY "/profiles.json");
  cluster_config(cfg);
  site(cfg, true);
  char *key = random_key(16);
  unsigned char token[32];
  require(RAND_bytes(token, 32) == 1, "Cannot generate token key.");
  put(ETC "/token.key", token, 32, 0400);
  write_text(ETC "/client-secret", fmt("%s\n", key), 0400);
  int backend_start = json_object_get_int(get(cfg, "backend_port_start"));
  write_text(ENV,
             fmt("WEB_BACKEND_PORT=%d\nWEB_STATS_PORT=%d\nWEB_NAT_INFO=%s\nWEB_PROXY_TAG=%s\n"
                 "WEB_BACKEND_WORKERS=%d\nWEB_BACKEND_PORT_START=%d\nWEB_BACKEND_PORT_COUNT=%d\n",
                 opt.ports[2], stats_port, opt.nat ? opt.nat : "", opt.tag ? opt.tag : "",
                 opt.backend_workers < 0 ? 0 : opt.backend_workers,
                 backend_start, backend_start ? worker_count(cfg) - 1 : 0), 0644);
  Json *profiles = json_object_new_object(), *list = json_object_new_array(),
       *plain = json_object_new_object();
  json_object_object_add(profiles, "profiles", list);
  json_object_array_add(list, plain);
  setstr(plain, "name", "default");
  setstr(plain, "backend", address(opt.ports[2]));
  setstr(plain, "secret", key);
  setstr(plain, "carrier_mode", "https");
  profiles_update(profiles, stats_port);
  validate_relay(cfg, profiles, APP "/bin/tproxy-server");
  write_text(CONFIG, encode(cfg), 0644);
  write_text(PROFILES, encode(profiles), 0400);
  write_text(
      FRAGMENT,
      fmt("%s {\n    encode zstd gzip\n    header {\n        -Via\n"
          "        Strict-Transport-Security \"max-age=31536000\"\n    }\n%s    reverse_proxy 127.0.0.1:%d {\n"
          "        transport http {\n            response_header_timeout 40s\n        }\n    }\n}\n",
          opt.domain, worker_routes(cfg), opt.ports[0]),
      0644);
  write_text(ETC "/Caddyfile.before", original, 0600);
  for (int i = 0; units[i]; i++)
    copy_file(fmt("%s/systemd/%s", source, units[i]), fmt(UNIT "%s", units[i]), 0644);
  char *updated = fmt("%s\n" IMPORT "\n", original);
  char *tmp = temporary(opt.live, updated, strlen(updated), 0600);
  int rc = status("caddy", "validate", "--config", tmp, "--adapter", "caddyfile");
  unlink(tmp);
  require(!rc, "Caddy validation failed.");
  reload_units();
  manage(BACKEND, "start", true);
  manage(RELAY, "start", true);
  ready();
  verify_images();
  require(same(read_text(opt.live), original), "Caddyfile changed during installation.");
  write_text(opt.live, updated, 0);
  reload_caddy();
  manage(TIMER, "start", true);
}
static void update_setting(const char *name, const char *value) {
  char *data = read_text(ENV), *line = data;
  char *before = setting(name);
  if (before && same(before, value))
    return;
  while (*line) {
    char *next = strchr(line, '\n');
    if (!strncmp(line, name, strlen(name)) && line[strlen(name)] == '=') {
      write_text(ENV, fmt("%.*s%s=%s\n%s", (int)(line - data), data, name, value, next ? next + 1 : ""), 0);
      return;
    }
    if (!next)
      break;
    line = next + 1;
  }
  write_text(ENV, fmt("%s\n%s=%s\n", data, name, value), 0);
}
static void upgrade(void) {
  build_lock();
  private_file(PROFILES);
  private_file(ETC "/token.key");
  private_file(CURRENT "/proxy-secret");
  Json *cfg = json(CONFIG), *profiles = json(PROFILES);
  opt.ports[0] = local_port(field(cfg, "listen"));
  opt.ports[1] = local_port(field(cfg, "admin_listen"));
  opt.ports[2] = port_number(setting("WEB_BACKEND_PORT"));
  bool scaling = opt.workers || opt.worker_port || opt.backend_workers >= 0 || opt.backend_port_start >= 0;
  if (get(cfg, "public_upstream")) {
    const char *origin = field(cfg, "public_upstream");
    if (!strncmp(origin, "http://127.0.0.1:", 17))
      opt.upstream = fmt("%s", origin);
  }
  char *old = setting("WEB_STATS_PORT");
  int port = choose_port(old && *old ? port_number(old) : 0);
  profiles_update(profiles, port);
  cluster_config(cfg);
  if (opt.theme)
    site(cfg, false);
  validate_pair(CURRENT, fmt("%s/build/mtproto-proxy", source));
  validate_relay(cfg, profiles, fmt("%s/build/tproxy-server", source));
  bool dashboard = exists(ETC "/dashboard.json");

  if (dashboard) {
    Json *settings = json(ETC "/dashboard.json");
    require(json_object_get_int(get(settings, "native_port")) != port,
            "The new WEB statistics port conflicts with the pinned native port.");
    if (json_object_get_int(get(settings, "web_port")) != port) {
      json_object_object_add(settings, "web_port", json_object_new_int(port));
      write_text(ETC "/dashboard.json", encode(settings), 0);
    }
  }
  programs_install();
  write_text(CURRENT "/bundle", bundle(CURRENT), 0400);
  write_text(PROFILES, encode(profiles), 0400);
  if (opt.theme || opt.max_sessions || scaling)
    write_text(CONFIG, encode(cfg), 0);
  if (opt.backend_workers >= 0)
    update_setting("WEB_BACKEND_WORKERS", fmt("%d", opt.backend_workers));
  if (opt.backend_port_start >= 0 || get(cfg, "backend_port_start")) {
    int first = json_object_get_int(get(cfg, "backend_port_start"));
    update_setting("WEB_BACKEND_PORT_START", fmt("%d", first));
    update_setting("WEB_BACKEND_PORT_COUNT", fmt("%d", first ? worker_count(cfg) - 1 : 0));
  }
  if (scaling) {
    update_worker_routes(cfg);
    if (changed(FRAGMENT)) validate_caddy(opt.live);
  }
  update_setting("WEB_STATS_PORT", fmt("%d", port));
  if (opt.tag)
    update_setting("WEB_PROXY_TAG", opt.tag);
  if (dashboard)
    dashboard_unit(DASH);
  // Leave the native dashboard, operator timer schedule and Caddyfile intact.
  for (int i = 0; units[i]; ++i)
    if (!same(units[i], TIMER))
      copy_file(fmt("%s/systemd/%s", source, units[i]), fmt(UNIT "%s", units[i]), 0644);
  save_release();
  activate();
  if (changed(FRAGMENT)) reload_caddy();
  info("WEB software verified.");
}
static char *mapping(void) {
  char *local = detect_ip(false);
  char *ip = opt.nat ? strchr(opt.nat, ':') + 1 : opt.ip ? opt.ip : detect_ip(true);
  require(ip && (opt.nat || local), "Cannot determine IPv4 mapping. Supply --nat-info.");
  struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *records = NULL;
  require(!getaddrinfo(opt.domain, NULL, &hints, &records) && records, "Check the DNS A record for %s.",
          opt.domain);
  struct in_addr address4;
  inet_pton(AF_INET, ip, &address4);
  for (struct addrinfo *p = records; p; p = p->ai_next) {
    require(((struct sockaddr_in *)p->ai_addr)->sin_addr.s_addr == address4.s_addr,
            "DNS must point directly to %s.", ip);
  }
  freeaddrinfo(records);
  return opt.nat ? opt.nat : same(ip, local) ? "" : fmt("%s:%s", local, ip);
}
static void start(void) {
  if (!exists(CONFIG)) {
    fresh_paths();
    opt.nat = mapping();
    if (!opt.theme) {
      unsigned char r;
      require(RAND_bytes(&r, 1) == 1, "Randomness unavailable.");
      opt.theme = fmt("%s", themes[r % 4]);
    }
    prepare();
    install();
    info(fmt("Published %s", opt.theme));
  } else {
    Json *cfg = json(CONFIG), *profiles = json(PROFILES);
    require(same(opt.domain, field(cfg, "public_hostname")), "Unexpected domain for this deployment.");
    if (opt.theme)
      require(get(cfg, "public_dir") && same(read_text(fmt("%s/index.html", field(cfg, "public_dir"))),
                                             read_text(fmt("%s/sites/%s/index.html", source, opt.theme))),
              "Use upgrade --theme to change the site.");
    if (opt.carrier)
      require(same(opt.carrier, field(json_object_array_get_idx(profile_list(profiles), 0), "carrier_mode")),
              "Use carrier MODE to change carriers.");
    if (opt.dd)
      require(find_profile(profiles, client_secret(), true), "Use upgrade --enable-dd for this deployment.");
    if (opt.nat || opt.ip)
      require(same(mapping(), setting("WEB_NAT_INFO") ?: ""), "The supplied NAT mapping differs.");
    check_ports();
    manage("caddy.service", "start", false);
    // A repeat start verifies the requested options but preserves all profiles.
    opt.theme = opt.carrier = NULL;
    if (!same(source, APP)) upgrade();
    else {
      if (opt.tag) update_setting("WEB_PROXY_TAG", opt.tag);
      activate();
    }
    manage(TIMER, "start", false);
  }
  https(json(CONFIG), opt.wait);
  commit();
}
void web(void) {
  if (same(opt.action, "refresh") || same(opt.action, "rollback"))
    refresh(same(opt.action, "rollback"));
  else if (same(opt.action, "link"))
    links(same(opt.mode, "dd"));
  else if (same(opt.action, "upgrade"))
    upgrade();
  else if (same(opt.action, "rollback-software")) {
    restore_release();
    if (changed(FRAGMENT)) validate_caddy(opt.live);
    activate();
    if (changed(FRAGMENT)) reload_caddy();
    info("Previous WEB software restored.");
  }
  else if (same(opt.action, "carrier")) {
    private_file(PROFILES);
    Json *profiles = json(PROFILES);
    profiles_update(profiles, 0);
    validate_relay(json(CONFIG), profiles, APP "/bin/tproxy-server");
    write_text(PROFILES, encode(profiles), 0400);
    manage(RELAY, "restart", false);
    ready();
    info(fmt("Carrier set to %s", opt.carrier));
  } else if (same(opt.action, "check")) {
    ready();
    if (!geteuid()) verify_images();
    info("Relay, backend and upstream RPC are ready.");
    if (opt.ws_check) {
      require(geteuid() == 0, "Use sudo to check the private WEB profile.");
      bool dd = same(opt.mode, "dd");
      private_file(PROFILES);
      Json *profile = find_profile(json(PROFILES), client_secret(), dd);
      require(profile && same(field(profile, "carrier_mode"), "websocket"),
              "This check needs an enabled multiplexed websocket profile.");
      Json *cfg = json(CONFIG);
      require(!get(cfg, "base_path") || !*field(cfg, "base_path"), "This check supports root deployments.");
      const char *host = field(cfg, "public_hostname");
      hostname_check(host);
      ws_check(host, field(profile, "secret"), opt.origin_check);
      return;
    }
    if (opt.public_check)
      https(json(CONFIG), 10);
    // Dashboard URLs are credentials. Only print them on an explicit link request.
  } else {
    if (same(opt.action, "install"))
      install();
    else
      start();
    links(false);
    if (opt.dd)
      links(true);
    if (exists(ETC "/dashboard.json"))
      show_dashboard(ETC);
  }
}

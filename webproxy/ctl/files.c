// The controller is a single-command process. Keep rollback records until
// every affected service and the Caddy reload have succeeded.
#include "ctl.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <libgen.h>
#include <openssl/rand.h>
#include <curl/curl.h>

static volatile sig_atomic_t interrupted;
static bool rolling_back, committed, reloaded, caddy_changed, swapped, prepared;
struct change {
  const char *file, *backup;
  bool dir;
  struct change *next;
};
static struct change *changes;
static struct service {
  const char *name;
  bool running, enabled, enable_attempted;
} services[8];
static size_t count;

_Noreturn void fail(const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  fputs("ERROR: ", stderr);
  vfprintf(stderr, format, ap);
  fputc('\n', stderr);
  va_end(ap);
  if (rolling_back)
    _exit(1);
  exit(1);
}

void info(const char *message) {
  printf(isatty(1) && !getenv("NO_COLOR") ? "\033[1;36m[WEB]\033[0m %s\n" : "[WEB] %s\n", message);
  fflush(stdout);
}

// Short-lived strings are owned by this invocation, including undo paths.
char *fmt(const char *format, ...) {
  va_list ap;
  char *p;
  va_start(ap, format);
  int n = vasprintf(&p, format, ap);
  va_end(ap);
  require(n >= 0, "Out of memory.");
  return p;
}
static void cancel(int sig) { interrupted = sig; }
void checkpoint(void) { require(!interrupted, "Interrupted by signal %d.", (int)interrupted); }

int execute(const char **args, char **out) {
  checkpoint();
  FILE *file = out ? tmpfile() : NULL;
  if (out)
    syscheck(file, "tmpfile");
  pid_t child = fork();
  syscheck(child >= 0, "fork");
  if (!child) {
    if (out && dup2(fileno(file), STDOUT_FILENO) < 0)
      _exit(126);
    execvp(args[0], (char *const *)args);
    _exit(127);
  }
  int code;
  while (waitpid(child, &code, 0) < 0)
    syscheck(errno == EINTR, "waitpid");
  if (out) {
    long n = ftell(file);
    require(n >= 0 && n < 1048576, "Invalid command output.");
    rewind(file);
    *out = calloc(1, (size_t)n + 1);
    require(*out && fread(*out, 1, n, file) == (size_t)n, "Cannot read command output.");
    fclose(file);
    while (n && (*out)[n - 1] == '\n')
      (*out)[--n] = 0;
  }
  checkpoint();
  return WIFEXITED(code) ? WEXITSTATUS(code) : 128;
}

char *capture(const char **argv) {
  char *value;
  require(!execute(argv, &value), "%s failed.", argv[0]);
  return value;
}

bool exists(const char *path) {
  struct stat st;
  if (!lstat(path, &st))
    return true;
  syscheck(errno == ENOENT, path);
  return false;
}
static struct stat inspect(const char *path, bool dir) {
  struct stat st;
  syscheck(lstat(path, &st) == 0, path);
  require(dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode), "Unexpected file type: %s", path);
  return st;
}
void private_file(const char *path) {
  struct stat st = inspect(path, false);
  require(!st.st_uid && !(st.st_mode & 077), "Expected a root-only file: %s", path);
}
void lock_file(const char *path, int operation) {
  int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  struct stat st;
  syscheck(fd >= 0 && fstat(fd, &st) == 0, path);
  require(S_ISREG(st.st_mode) && st.st_nlink == 1 && (!st.st_uid || operation == LOCK_SH), "Unsafe lock: %s",
          path);
  syscheck(!flock(fd, operation), path);
}
static void record(const char *path, const char *backup, bool dir) {
  struct change *c = malloc(sizeof(*c));
  require(c, "Out of memory.");
  *c = (struct change){fmt("%s", path), backup, dir, changes};
  changes = c;
}
void directory(const char *path, mode_t mode) {
  if (exists(path)) {
    struct stat st = inspect(path, true);
    require(!st.st_uid && !(st.st_mode & 0022), "Unsafe installation directory: %s", path);
    return;
  }
  syscheck(!mkdir(path, mode), path);
  if (!same(path, STAGING) && !same(path, PREVIOUS))
    record(path, NULL, true);
}
void sync_parent(const char *path) {
  int fd = open(dirname(fmt("%s", path)), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  syscheck(fd >= 0 && !fsync(fd) && !close(fd), path);
}
char *read_file(const char *path, size_t *n) {
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  struct stat st;
  syscheck(fd >= 0 && !fstat(fd, &st), path);
  require(S_ISREG(st.st_mode) && st.st_size >= 0 && st.st_size <= 128 * 1024 * 1024, "Invalid file: %s",
          path);
  *n = st.st_size;
  char *buf = malloc(*n + 1);
  require(buf, "Out of memory.");
  for (size_t i = 0; i < *n;) {
    ssize_t got = read(fd, buf + i, *n - i);
    syscheck(got > 0, path);
    i += got;
  }
  char extra;
  require(read(fd, &extra, 1) == 0, "File changed: %s", path);
  close(fd);
  buf[*n] = 0;
  return buf;
}
char *read_text(const char *path) {
  size_t n;
  char *s = read_file(path, &n);
  require(strlen(s) == n, "Unexpected NUL in %s", path);
  return s;
}
char *temporary(const char *path, const void *buf, size_t n, mode_t mode) {
  char *tmp = fmt("%s/.mtproxy-XXXXXX", dirname(fmt("%s", path)));
  int fd = mkostemp(tmp, O_CLOEXEC);
  syscheck(fd >= 0, tmp);
  for (size_t i = 0; i < n;) {
    ssize_t written = write(fd, (const char *)buf + i, n - i);
    if (written <= 0) {
      unlink(tmp);
      fail("Write failed: %s", path);
    }
    i += written;
  }
  if (fchmod(fd, mode) || fsync(fd) || close(fd)) {
    unlink(tmp);
    fail("Cannot sync %s", path);
  }
  return tmp;
}
static void backup(const char *path) {
  char *save = NULL;
  if (exists(path)) {
    inspect(path, false);
    save = fmt("%s/.mtproxy-old-%s", dirname(fmt("%s", path)), random_key(12));
    syscheck(!link(path, save), path);
  }
  record(path, save, false);
}
void put(const char *path, const void *buf, size_t n, mode_t mode) {
  checkpoint();
  struct stat old = {0};
  if (exists(path)) {
    old = inspect(path, false);
    if (!mode)
      mode = old.st_mode & 0777;
    if (old.st_size == (off_t)n && (old.st_mode & 07777) == mode) {
      size_t size;
      char *previous = read_file(path, &size);
      bool identical = size == n && (!n || !memcmp(buf, previous, n));
      free(previous);
      if (identical) return;
    }
  }
  // Staging is disposable. File-level undo paths cannot follow a directory
  // exchange, so only the two exchanges are journaled for a refresh.
  if (strncmp(path, STAGING "/", sizeof(STAGING)))
    backup(path);
  char *tmp = temporary(path, buf, n, mode ? mode : 0644);
  if ((old.st_ino && chown(tmp, old.st_uid, old.st_gid)) || rename(tmp, path)) {
    unlink(tmp);
    fail("Cannot install %s: %s", path, strerror(errno));
  }
  sync_parent(path);
}
void write_text(const char *path, const char *s, mode_t mode) { put(path, s, strlen(s), mode); }
void remove_file(const char *path) {
  if (exists(path)) {
    backup(path);
    syscheck(!unlink(path), path);
  }
}
void copy_file(const char *from, const char *to, mode_t mode) {
  size_t n;
  char *data = read_file(from, &n);
  put(to, data, n, mode);
  free(data);
}
// Keep exactly one previous software change. Only fixed managed paths
// participate. Dashboard history and Telegram route refreshes are separate.
#define LAST ETC "/software.previous"
static const char *const managed[] = {
  APP "/bin/mtproto-proxy", APP "/bin/tproxy-server", APP "/bin/webproxyctl",
  APP "/bin/mtproxy-stats", APP "/bin/run-backend.sh", APP "/stats/index.html",
  APP "/stats/dashboard.js", APP "/stats/dashboard.css", APP "/systemd/" DASH,
  APP "/systemd/" STANDALONE, UNIT BACKEND, UNIT RELAY, UNIT REFRESH, UNIT DASH,
  CONFIG, PROFILES, ENV, ETC "/dashboard.json", CURRENT "/bundle", FRAGMENT, NULL
};
static struct change *original(const char *path) {
  struct change *first = NULL;
  for (struct change *c = changes; c; c = c->next)
    if (!c->dir && same(path, c->file)) first = c;
  return first;
}
bool changed(const char *path) { return original(path) != NULL; }
static char *fingerprint(const char *path) {
  char *digest = output("sha256sum", "--", path);
  require(strlen(digest) > 64, "Cannot fingerprint release.");
  digest[64] = 0;
  return digest;
}
void save_release(void) {
  Json *manifest = json_object_new_object();
  bool any = false;
  for (int i = 0; managed[i]; ++i) {
    const char *path = managed[i];
    struct change *c = original(path);
    if (!c) continue;
    if (!any) directory(LAST, 0700);
    any = true;
    char *slot = fmt(LAST "/%d", i);
    int mode = 0;
    if (c->backup) {
      mode = inspect(c->backup, false).st_mode & 0777;
      require(mode, "Cannot save a file with mode 000.");
      copy_file(c->backup, slot, 0600);
    } else remove_file(slot);
    Json *entry = json_object_new_object();
    json_object_object_add(entry, "mode", json_object_new_int(mode));
    setstr(entry, "current", fingerprint(path));
    setstr(entry, "old", mode ? fingerprint(slot) : "");
    json_object_object_add(manifest, path, entry);
  }
  if (any) write_text(LAST "/manifest", encode(manifest), 0600);
  json_object_put(manifest);
}
void restore_release(void) {
  private_file(LAST "/manifest");
  Json *manifest = json(LAST "/manifest");
  int restored = 0;
  for (int i = 0; managed[i]; ++i) {
    const char *path = managed[i];
    Json *entry = get(manifest, path);
    if (!entry) continue;
    require(same(fingerprint(path), field(entry, "current")),
            "Managed file changed after upgrade: %s. Restore from your backup.", path);
    char *slot = fmt(LAST "/%d", i);
    int mode = json_object_get_int(get(entry, "mode"));
    require(mode >= 0 && mode <= 0777, "Invalid release permissions.");
    if (mode) {
      private_file(slot);
      require(same(fingerprint(slot), field(entry, "old")), "Previous file failed verification.");
      copy_file(slot, path, (mode_t) mode);
    } else remove_file(path);
    ++restored;
  }
  require(restored && restored == json_object_object_length(manifest), "Unsupported release manifest.");
  remove_file(LAST "/manifest");
  json_object_put(manifest);
}

void exchange_pairs(void) {
  checkpoint();
  syscheck(!renameat2(AT_FDCWD, STAGING, AT_FDCWD, PREVIOUS, RENAME_EXCHANGE), "Stage Telegram credentials");
  prepared = true;
  sync_parent(PREVIOUS);
  syscheck(!renameat2(AT_FDCWD, CURRENT, AT_FDCWD, PREVIOUS, RENAME_EXCHANGE),
           "Exchange Telegram credentials");
  swapped = true;
  sync_parent(CURRENT);
}
Json *json(const char *path) {
  char *data = read_text(path);
  struct json_tokener *tok = json_tokener_new();
  require(tok, "Out of memory.");
  json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
  Json *j = json_tokener_parse_ex(tok, data, strlen(data) + 1);
  require(json_object_is_type(j, json_type_object), "Invalid JSON in %s", path);
  json_tokener_free(tok);
  free(data);
  return j;
}
const char *field(Json *j, const char *key) {
  Json *v = get(j, key);
  const char *s = json_object_get_string(v);
  require(json_object_is_type(v, json_type_string) && s && strlen(s) == (size_t)json_object_get_string_len(v),
          "Invalid %s", key);
  return s;
}
int numeric(const char *s, int min, int max) {
  require(s && *s && strlen(s) <= 5 && strspn(s, "0123456789") == strlen(s) && atoi(s) >= min &&
              atoi(s) <= max,
          "Expected an integer from %d to %d.", min, max);
  return atoi(s);
}
int port_number(const char *s) { return numeric(s, 1024, 65535); }
int local_port(const char *s) {
  require(!strncmp(s, "127.0.0.1:", 10), "Expected an IPv4 loopback listener.");
  return port_number(s + 10);
}
bool free_port(int port, bool any) {
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  syscheck(fd >= 0, "socket");
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(any ? INADDR_ANY : INADDR_LOOPBACK)};
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  bool ok = !bind(fd, (void *)&addr, sizeof(addr));
  close(fd);
  return ok;
}
char *setting(const char *name) {
  char *lines = read_text(ENV), *line, *result = NULL;
  while ((line = strsep(&lines, "\n"))) {
    if (!strncmp(line, name, strlen(name)) && line[strlen(name)] == '=') {
      require(!result, "Duplicate setting %s", name);
      result = line + strlen(name) + 1;
    }
  }
  return result;
}
char *random_key(int bytes) {
  unsigned char data[32];
  char *key = calloc(1, 65);
  require(key && bytes > 0 && bytes <= 32 && RAND_bytes(data, bytes) == 1, "Secure randomness unavailable.");
  if (bytes == 16) {
    for (int i = 0; i < bytes; i++)
      sprintf(key + 2 * i, "%02x", data[i]);
  } else
    base64url(data, bytes, key);
  return key;
}
struct response {
  char *data;
  size_t length;
};
static size_t receive(char *p, size_t width, size_t items, void *arg) {
  struct response *r = arg;
  size_t size = width * items;
  if (size > 8 * 1024 * 1024 - r->length)
    return 0;
  char *data = realloc(r->data, r->length + size + 1);
  if (!data)
    return 0;
  memcpy(data + r->length, p, size);
  r->length += size;
  data[r->length] = 0;
  r->data = data;
  return size;
}
char *fetch(const char *url, int seconds) {
  CURL *curl = curl_easy_init();
  require(curl, "Cannot initialize HTTP.");
  struct response r = {0};
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_PROXY, "");
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, (long)seconds);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r);
  CURLcode code = curl_easy_perform(curl);
  long http = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
  curl_easy_cleanup(curl);
  if (code != CURLE_OK || http != 200 || !r.data || strlen(r.data) != r.length) {
    free(r.data);
    return NULL;
  }
  return r.data;
}
int caddy_version(void) {
  char *s = output("caddy", "version");
  int a = 0, b = 0;
  if (*s == 'v')
    s++;
  return sscanf(s, "%d.%d", &a, &b) == 2 ? a * 100 + b : 0;
}
void validate_caddy(const char *file) {
  run("caddy", "validate", "--config", file, "--adapter", "caddyfile");
}
static int reload(void) {
  return status("caddy", "reload", "--config", opt.live, "--adapter", "caddyfile",
                opt.admin ? "--address" : NULL, opt.admin);
}
void reload_caddy(void) {
  caddy_changed = true;
  require(!reload(), "Caddy reload failed.");
}
bool active(const char *unit) {
  int rc = status("systemctl", "is-active", "--quiet", unit);
  require(rc == 0 || rc == 3 || rc == 4, "Cannot determine state of %s", unit);
  return !rc;
}
void manage(const char *unit, const char *action, bool enable) {
  require(count < sizeof(services) / sizeof(*services), "Too many service changes.");
  struct service *s = &services[count];
  s->name = unit;
  s->running = active(unit);
  if (s->running && !enable && action && same(action, "start"))
    return;
  count++;
  if (action)
    run("systemctl", action, unit);
  if (enable) {
    s->enabled = !status("systemctl", "is-enabled", "--quiet", unit);
    s->enable_attempted = true;
    run("systemctl", "enable", "--quiet", unit);
  }
}
void reload_units(void) {
  reloaded = true;
  run("systemctl", "daemon-reload");
}

static void finish(void) {
  if (committed)
    return;
  rolling_back = true;
  interrupted = 0;
  signal(SIGINT, SIG_IGN);
  signal(SIGTERM, SIG_IGN);
  signal(SIGHUP, SIG_IGN);
  bool bad = false, verify = false;
  if (swapped) {
    if (renameat2(AT_FDCWD, CURRENT, AT_FDCWD, PREVIOUS, RENAME_EXCHANGE)) {
      perror("Pair rollback failed. Keep telegram.previous for recovery");
      return;
    }
    sync_parent(CURRENT);
  }
  if (prepared) {
    syscheck(!renameat2(AT_FDCWD, STAGING, AT_FDCWD, PREVIOUS, RENAME_EXCHANGE),
             "Restore prior rollback pair");
    sync_parent(PREVIOUS);
  }
  for (size_t i = count; i; i--) {
    struct service *s = &services[i - 1];
    if (s->enable_attempted && !s->enabled)
      bad |= status("systemctl", "disable", "--quiet", s->name) != 0;
    if (!s->running)
      bad |= status("systemctl", "stop", s->name) != 0;
  }
  for (struct change *c = changes; c; c = c->next) {
    if (c->dir) {
      if (rmdir(c->file) && errno != ENOENT)
        bad = true;
    } else if (c->backup) {
      if (rename(c->backup, c->file)) {
        perror(c->backup);
        bad = true;
      } else
        unlink(c->backup);
    } else if (unlink(c->file) && errno != ENOENT)
      bad = true;
  }
  if (reloaded)
    bad |= status("systemctl", "daemon-reload") != 0;
  for (size_t i = 0; i < count; i++)
    if (services[i].running) {
      bad |= status("systemctl", "restart", services[i].name) != 0;
      if (same(services[i].name, BACKEND) || same(services[i].name, RELAY))
        verify = true;
    }
  if (caddy_changed)
    bad |= reload() != 0;
  if (bad)
    fprintf(stderr, "Rollback incomplete. Check restored files and service logs.\n");
  if (verify) {
    info("Checking restored WEB readiness.");
    ready();
  }
}
void begin(void) {
  signal(SIGINT, cancel);
  signal(SIGTERM, cancel);
  signal(SIGHUP, cancel);
  signal(SIGPIPE, SIG_IGN);
  atexit(finish);
}
void commit(void) {
  if (committed)
    return;
  checkpoint();
  if (swapped) {
    syscheck(!unlink(CURRENT "/.pending"), "Confirm Telegram pair");
    sync_parent(CURRENT);
  }
  committed = true;
  for (struct change *c = changes; c; c = c->next)
    if (c->backup && unlink(c->backup))
      perror(c->backup);
}

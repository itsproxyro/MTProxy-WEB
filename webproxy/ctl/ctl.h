#ifndef WEBPROXY_CTL_H
#define WEBPROXY_CTL_H
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <json-c/json.h>
#include "../relay/secret.h"
#include "../relay/workers.h"

#define ETC "/etc/mtproxy-web"
#define APP "/opt/mtproxy-web"
#define HTTP_ETC "/etc/mtproxy-stats"
#define HTTP_APP "/opt/mtproxy-stats"
#define UNIT "/etc/systemd/system/"
#define BACKEND "mtproxy-web-backend.service"
#define RELAY "mtproxy-web-relay.service"
#define TIMER "mtproxy-web-refresh.timer"
#define REFRESH "mtproxy-web-refresh.service"
#define DASH "mtproxy-web-stats.service"
#define STANDALONE "mtproxy-stats.service"
#define ENV ETC "/backend.env"
#define CONFIG ETC "/relay.json"
#define PROFILES ETC "/profiles.json"
#define FRAGMENT ETC "/Caddyfile"
#define IMPORT "import " FRAGMENT
#define CURRENT ETC "/telegram"
#define PREVIOUS ETC "/telegram.previous"
#define STAGING ETC "/telegram.staging"

typedef struct json_object Json;
struct options {
  char *action, *sub, *domain, *site, *upstream, *theme, *carrier, *nat, *ip, *tag, *live, *admin, *mode;
  int ports[3], stats, native, port, wait;
  bool dd, rotate, update, public_check, ws_check, origin_check;
  int max_sessions, workers, worker_port, backend_workers, backend_port_start;
};
extern struct options opt;
extern char *source;

#define same(a, b) (strcmp((a), (b)) == 0)
#define require(ok, ...)                                                                                     \
  do {                                                                                                       \
    if (!(ok))                                                                                               \
      fail(__VA_ARGS__);                                                                                     \
  } while (0)
#define syscheck(ok, path) require((ok), "%s: %s", path, strerror(errno))
#define status(...) execute((const char *[]){__VA_ARGS__, NULL}, NULL)
#define run(...) require(status(__VA_ARGS__) == 0, "%s failed.", ((const char *[]){__VA_ARGS__})[0])
#define output(...) capture((const char *[]){__VA_ARGS__, NULL})
#define setstr(j, k, v) json_object_object_add(j, k, json_object_new_string(v))
#define get(j, k) json_object_object_get(j, k)
#define encode(j) json_object_to_json_string_ext(j, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE)
_Noreturn void fail(const char *format, ...) __attribute__((format(printf, 1, 2)));
char *fmt(const char *format, ...) __attribute__((format(printf, 1, 2)));
void info(const char *message);
void checkpoint(void);
void begin(void);
void commit(void);
bool changed(const char *file);
void save_release(void);
void restore_release(void);
int execute(const char **argv, char **out);
char *capture(const char **argv);
bool exists(const char *path);
void directory(const char *path, mode_t mode);
void private_file(const char *path);
void lock_file(const char *path, int operation);
char *read_file(const char *path, size_t *len);
char *read_text(const char *path);
char *temporary(const char *path, const void *buf, size_t n, mode_t mode);
void put(const char *path, const void *buf, size_t n, mode_t mode);
void write_text(const char *path, const char *text, mode_t mode);
void copy_file(const char *from, const char *to, mode_t mode);
void remove_file(const char *path);
void exchange_pairs(void);
void sync_parent(const char *path);
Json *json(const char *path);
const char *field(Json *j, const char *key);
int numeric(const char *s, int min, int max);
int port_number(const char *s);
int local_port(const char *s);
bool free_port(int port, bool any);
char *setting(const char *name);
char *random_key(int bytes);
char *fetch(const char *url, int seconds);
int caddy_version(void);
void validate_caddy(const char *path);
void reload_caddy(void);
bool active(const char *unit);
void manage(const char *unit, const char *action, bool enable);
void reload_units(void);
void package_dashboard(const char *app);
void dashboard_unit(const char *unit);
void dashboard_ready(const char *etc);
void show_dashboard(const char *etc);
void stats(void);
void prepare(void);
void web(void);
void hostname_check(const char *s);
void ws_check(const char *host, const char *secret, bool local);
void ready(void);
void recover_refresh(void);
void check_ports(void);
bool valid_ip(const char *address, bool global);
char *detect_ip(bool public_only);
void caddy_package(bool upgrade);
#endif

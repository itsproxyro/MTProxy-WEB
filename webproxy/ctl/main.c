#include "ctl.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <libgen.h>
#include <sys/file.h>
#include <sys/utsname.h>

struct options opt = {.ports = {18180, 18181, 12398},
                      .native = -1,
                      .backend_workers = -1,
                      .backend_port_start = -1,
                      .mode = "plain",
                      .wait = 90,
                      .live = "/etc/caddy/Caddyfile"};
char *source;
static void help(void) {
  puts("webproxyctl prepare | start DOMAIN [--theme NAME] [-P TAG] [--enable-dd]\n"
       "webproxyctl install --domain DOMAIN (--site-dir DIR | --site-upstream URL) [--enable-dd]\n"
       "webproxyctl upgrade [--theme NAME] [--stats-port PORT] [--proxy-tag TAG | --clear-proxy-tag] "
       "[--enable-dd] [--max-sessions N]\n"
       "Scale with start/install/upgrade --workers N [--worker-port PORT] [--max-sessions N]\n"
       "                         [--backend-workers N] [--backend-port-start PORT]\n"
       "webproxyctl refresh | rollback | rollback-software | check [--public] | carrier MODE\n"
       "webproxyctl check --websocket [--origin] [--secret-mode plain|dd]\n"
       "webproxyctl link [--secret-mode plain|dd]\n"
       "webproxyctl stats link | stats enable [--ip IP] [--update-caddy] [--native-port PORT|auto] "
       "[--rotate]\n"
       "webproxyctl stats enable-http [--ip IP] [--port PORT] [--native-port PORT|auto] [--rotate]\n"
       "See webproxy/README.md for DNS, NAT, ports and Caddy options.");
}
bool valid_ip(const char *s, bool global) {
  struct in_addr a;
  if (!s || inet_pton(AF_INET, s, &a) != 1)
    return false;
  uint32_t ip = ntohl(a.s_addr);
  if (!ip || ip >= 0xe0000000)
    return false;
  if (!global)
    return true;
  unsigned first = ip >> 24;
  return first && first != 10 && first != 127 && (ip >> 22) != 0x191 && (ip >> 16) != 0xa9fe &&
         (ip >> 20) != 0xac1 && (ip >> 16) != 0xc0a8 && (ip >> 17) != 0x6309 && (ip >> 8) != 0xc00000 &&
         (ip >> 8) != 0xc00002 && (ip >> 8) != 0xc63364 && (ip >> 8) != 0xcb0071;
}
char *detect_ip(bool public_only) {
  struct sockaddr_in dst = {
      .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(0x01010101)};
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  socklen_t n = sizeof(dst);
  char local[INET_ADDRSTRLEN];
  bool ok = fd >= 0 && !connect(fd, (void *)&dst, n) && !getsockname(fd, (void *)&dst, &n) &&
            inet_ntop(AF_INET, &dst.sin_addr, local, sizeof(local));
  if (fd >= 0)
    close(fd);
  if (!public_only || (ok && valid_ip(local, true)))
    return ok ? fmt("%s", local) : NULL;
  char *s = fetch("https://api.ipify.org", 6);
  if (s)
    s[strcspn(s, "\r\n")] = 0;
  return valid_ip(s, true) ? s : NULL;
}
void hostname_check(const char *s) {
  require(s && strlen(s) <= 253 && strchr(s, '.'), "Use a lowercase DNS hostname.");
  char *p = fmt("%s", s), *label;
  while ((label = strsep(&p, "."))) {
    size_t n = strlen(label);
    require(n && n <= 63 && *label != '-' && label[n - 1] != '-' &&
                strspn(label, "abcdefghijklmnopqrstuvwxyz0123456789-") == n &&
                (p || strspn(label, "0123456789") != n),
            "Invalid DNS hostname.");
  }
}
static void parse(int argc, char **argv) {
  if (argc < 2) {
    help();
    exit(2);
  }
  for (int i = 1; i < argc; i++)
    if (same(argv[i], "-h") || same(argv[i], "--help")) {
      help();
      exit(0);
    }
  opt.action = argv[1];
  bool start = same(opt.action, "start"), install = same(opt.action, "install"),
       upgrade = same(opt.action, "upgrade"), link_cmd = same(opt.action, "link"),
       carrier = same(opt.action, "carrier"), dashboard = same(opt.action, "stats");
  require(start || install || upgrade || link_cmd || carrier || dashboard || same(opt.action, "check") ||
              same(opt.action, "rollback-software") || same(opt.action, "prepare") || same(opt.action, "refresh") || same(opt.action, "rollback"),
          "Unknown command.");
  int i = 2;
  if (start || dashboard || carrier) {
    require(argc > 2, "Missing domain, stats action or carrier mode.");
    if (start)
      opt.domain = argv[i++];
    if (dashboard)
      opt.sub = argv[i++];
    if (carrier)
      opt.carrier = argv[i++];
  }
  bool enable = dashboard && same(opt.sub, "enable"), http = dashboard && same(opt.sub, "enable-http");
  if (dashboard)
    require(enable || http || same(opt.sub, "link"), "Unknown stats command.");
  while (i < argc) {
    char *arg = argv[i++], *value = NULL;
    if (same(arg, "--enable-dd") && (upgrade || install || start)) {
      opt.dd = true;
      continue;
    }
    if (same(arg, "--websocket") && same(opt.action, "check")) {
      opt.ws_check = true;
      continue;
    }
    if (same(arg, "--origin") && same(opt.action, "check")) {
      opt.origin_check = true;
      continue;
    }
    if (same(arg, "--public") && same(opt.action, "check")) {
      opt.public_check = true;
      continue;
    }
    if (same(arg, "--rotate") && (enable || http)) {
      opt.rotate = true;
      continue;
    }
    if (same(arg, "--update-caddy") && enable) {
      opt.update = true;
      continue;
    }
    if (same(arg, "--clear-proxy-tag") && upgrade && !opt.tag) {
      opt.tag = "";
      continue;
    }
    if ((value = strchr(arg, '=')))
      *value++ = 0;
    else {
      require(i < argc, "Missing option value.");
      value = argv[i++];
    }
    require(*value, "Empty option value.");
    if (same(arg, "--domain") && install)
      opt.domain = value;
    else if (same(arg, "--site-dir") && install)
      opt.site = value;
    else if (same(arg, "--site-upstream") && install) {
      require(!strncmp(value, "http://127.0.0.1:", 17), "Use an HTTP origin on 127.0.0.1.");
      if (value[strlen(value) - 1] == '/')
        value[strlen(value) - 1] = 0;
      opt.upstream = fmt("http://127.0.0.1:%d", numeric(value + 17, 1, 65535));
    } else if (same(arg, "--ports") && install && i + 1 < argc) {
      opt.ports[0] = port_number(value);
      opt.ports[1] = port_number(argv[i++]);
      opt.ports[2] = port_number(argv[i++]);
    } else if (same(arg, "--carrier") && (install || start || upgrade))
      opt.carrier = value;
    else if (same(arg, "--theme") && (upgrade || start))
      opt.theme = value;
    else if ((same(arg, "--proxy-tag") || same(arg, "-P")) && (install || upgrade || start) && !opt.tag) {
      require(strlen(value) == 32 && strspn(value, "abcdefABCDEF0123456789") == 32,
              "Expected a 32-digit hexadecimal proxy tag.");
      for (char *c = value; *c; c++)
        *c = tolower((unsigned char)*c);
      opt.tag = value;
    } else if (same(arg, "--public-ip") && start)
      opt.ip = value;
    else if (same(arg, "--nat-info") && (start || install)) {
      char *s = fmt("%s", value), *local = strsep(&s, ":");
      require(valid_ip(local, false) && valid_ip(s, start), "Use local-IPv4:public-IPv4 for NAT.");
      opt.nat = value;
    } else if (same(arg, "--https-wait") && start)
      opt.wait = numeric(value, 1, 600);
    else if (same(arg, "--stats-port") && (install || upgrade))
      opt.stats = port_number(value);
    else if (same(arg, "--caddyfile") && (install || enable || start || upgrade || same(opt.action, "rollback-software")))
      opt.live = value;
    else if (same(arg, "--caddy-admin") && (install || enable || start || upgrade || same(opt.action, "rollback-software")))
      opt.admin = value;
    else if (same(arg, "--max-sessions") && (start || install || upgrade))
      opt.max_sessions = numeric(value, 1, MAX_SESSION_LIMIT);
    else if (same(arg, "--workers") && (start || install || upgrade))
      opt.workers = numeric(value, 1, MAX_RELAY_WORKERS);
    else if (same(arg, "--worker-port") && (start || install || upgrade))
      opt.worker_port = port_number(value);
    else if (same(arg, "--backend-workers") && (start || install || upgrade))
      opt.backend_workers = numeric(value, 0, MAX_WEB_BACKEND_WORKERS);
    else if (same(arg, "--backend-port-start") && (start || install || upgrade))
      opt.backend_port_start = numeric(value, 0, 65535);
    else if (same(arg, "--secret-mode") && (link_cmd || same(opt.action, "check")))
      opt.mode = value;
    else if (same(arg, "--ip") && (enable || http))
      opt.ip = value;
    else if (same(arg, "--port") && http)
      opt.port = port_number(value);
    else if (same(arg, "--native-port") && (enable || http))
      opt.native = same(value, "auto") ? 0 : port_number(value);
    else
      fail("Unsupported or conflicting option: %s", arg);
  }
  require(!opt.origin_check || opt.ws_check, "--origin requires --websocket.");
  require(!opt.ws_check || !opt.public_check, "Use --websocket and --public separately.");
  require(link_cmd || opt.ws_check || same(opt.mode, "plain"), "--secret-mode requires link or check --websocket.");
  if (start || install)
    hostname_check(opt.domain);
  if (install)
    require(!!opt.site != !!opt.upstream, "Select one public site directory or upstream.");
  require(same(opt.mode, "plain") || same(opt.mode, "dd"),
          "WEB supports plain or dd. Fake-TLS requires native -D.");
  if (opt.ip)
    require(!opt.nat && valid_ip(opt.ip, !http), "Invalid or conflicting IPv4 address.");
  if (opt.carrier)
    require(same(opt.carrier, "https") || same(opt.carrier, "https-lanes") ||
                same(opt.carrier, "websocket") || same(opt.carrier, "websocket-lanes"),
            "Unknown carrier mode.");
  if (opt.theme)
    require(same(opt.theme, "stillwater") || same(opt.theme, "privacy") || same(opt.theme, "signal-room") ||
                same(opt.theme, "formline"),
            "Unknown theme.");
}
void check_ports(void) {
  char *pid = NULL;
  if (execute((const char *[]){"systemctl", "show", "caddy.service", "-p", "MainPID", "--value", NULL}, &pid))
    pid = "";
  char *listeners = output("ss", "-H", "-ltnp", "( sport = :80 or sport = :443 )"), *line;
  while ((line = strsep(&listeners, "\n")) && *line) {
    char *owner = strstr(line, "pid=");
    require(owner && *pid && !same(pid, "0"),
            "TCP 80 or 443 is busy. Move other listeners before starting Caddy.");
    while (owner) {
      require(!strncmp(owner + 4, pid, strlen(pid)) && owner[4 + strlen(pid)] == ',',
              "Another service uses TCP 80 or 443.");
      owner = strstr(owner + 4, "pid=");
    }
  }
}
void caddy_package(bool upgrade) {
  setenv("DEBIAN_FRONTEND", "noninteractive", 1);
  if (upgrade) {
    char *active_path = realpath(output("sh", "-c", "command -v caddy"), NULL);
    char *packaged_path = realpath("/usr/bin/caddy", NULL);
    require(active_path && packaged_path && same(active_path, packaged_path) &&
                same(output("dpkg-query", "-W", "-f=${db:Status-Status}", "caddy"), "installed"),
            "Update the custom Caddy installation first.");
    run("apt-get", "update");
  }
  char *candidate = NULL;
  if (execute((const char *[]){"apt-cache", "show", "caddy", NULL}, &candidate) ||
      !strstr(candidate, "Version: ") || (upgrade && !exists("/etc/apt/sources.list.d/caddy-stable.list"))) {
    const char *list = "/etc/apt/sources.list.d/caddy-stable.list";
    const char *key = "/usr/share/keyrings/caddy-stable-archive-keyring.gpg";
    const char *repo = "https://dl.cloudsmith.io/public/caddy/stable";
    require(!exists(list), "Check the existing Caddy APT source.");
    run("apt-get", "install", "-y", "gnupg", "debian-keyring", "debian-archive-keyring");
    char *asc = output("curl", "-q", "-fsSL", "--retry", "2", "--max-time", "60", "--proto", "=https",
                       "--proto-redir", "=https", fmt("%s/gpg.key", repo));
    asc = fmt("%s\n", asc);
    char *tmp = temporary(key, asc, strlen(asc), 0600);
    char *bin = fmt("%s.gpg", tmp);
    int rc = status("gpg", "--batch", "--dearmor", "--output", bin, tmp);
    unlink(tmp);
    require(!rc, "Cannot import the Caddy signing key.");
    size_t n;
    char *data = read_file(bin, &n);
    unlink(bin);
    if (exists(key)) {
      size_t old;
      char *existing = read_file(key, &old);
      require(old == n && !memcmp(data, existing, n), "Review the existing Caddy signing key.");
    } else
      put(key, data, n, 0644);
    write_text(list, fmt("deb [signed-by=%s] %s/deb/debian any-version main\n", key, repo), 0644);
    run("apt-get", "update");
  }
  if (upgrade)
    run("apt-get", "install", "-y", "-o", "Dpkg::Options::=--force-confold", "--only-upgrade", "caddy");
  else
    run("apt-get", "install", "-y", "caddy");
}
void prepare(void) {
  struct utsname host;
  require(!uname(&host) && same(host.machine, "x86_64") && exists("/run/systemd/system") &&
              exists("/usr/bin/apt-get"),
          "Use Debian or Ubuntu amd64 with APT and systemd.");
  info("Checking ports and dependencies.");
  setenv("DEBIAN_FRONTEND", "noninteractive", 1);
  if (exists("/usr/bin/ss") || exists("/usr/sbin/ss"))
    check_ports();
  const char *packages[] = {"build-essential",
                            "libssl-dev",
                            "libcurl4-openssl-dev",
                            "libjson-c-dev",
                            "zlib1g-dev",
                            "libsqlite3-dev",
                            "ca-certificates",
                            "curl",
                            "iproute2",
                            NULL};
  const char *cmd[16] = {"apt-get", "install", "-y"};
  int n = 3;
  for (int i = 0; packages[i]; i++) {
    char *s = NULL;
    if (execute((const char *[]){"dpkg-query", "-W", "-f=${db:Status-Status}", packages[i], NULL}, &s) ||
        !same(s, "installed"))
      cmd[n++] = packages[i];
  }
  bool need = status("caddy", "version") != 0;
  if (need || n > 3)
    run("apt-get", "update");
  if (n > 3)
    require(!execute(cmd, NULL), "Failed to install dependencies.");
  check_ports();
  if (need)
    caddy_package(false);
  validate_caddy(opt.live);
  check_ports();
  run("systemctl", "start", "caddy.service");
  run("bash", fmt("%s/build.sh", source));
}
int main(int argc, char **argv) {
  parse(argc, argv);
  source = realpath("/proc/self/exe", NULL);
  syscheck(source, "controller path");
  source = dirname(dirname(source));
  bool check = same(opt.action, "check");
  if (!check) {
    require(geteuid() == 0, "Run this command with sudo.");
    umask(0022);
    lock_file("/run/lock/mtproxy-web.lock", LOCK_EX);
  }
  begin();
  if (!check)
    recover_refresh();
  if (same(opt.action, "prepare"))
    prepare();
  else if (same(opt.action, "stats"))
    stats();
  else
    web();
  commit();
  return 0;
}

#include "ctl.h"
#include <sys/file.h>
#include <time.h>

static int stored_port(Json *j, const char *key, int fallback) {
  if (!get(j, key))
    return fallback;
  require(json_object_is_type(get(j, key), json_type_int), "Invalid port in %s", key);
  return port_number(json_object_get_string(get(j, key)));
}
static char *dashboard_key(const char *path) {
  private_file(path);
  char *key = read_text(path);
  if (strlen(key) == 44 && key[43] == '\n')
    key[43] = 0;
  require(strlen(key) == 43 &&
              strspn(key, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == 43,
          "Invalid dashboard key. Use --rotate to replace it.");
  return key;
}
void show_dashboard(const char *etc) {
  const char *dirs[] = {HTTP_ETC, ETC};
  bool found = false;
  for (int i = 0; i < 2; i++) {
    if (etc && !same(etc, dirs[i]))
      continue;
    char *path = fmt("%s/dashboard.json", dirs[i]);
    if (!exists(path))
      continue;
    Json *settings = json(path);
    char *key = dashboard_key(fmt("%s/dashboard.key", dirs[i]));
    if (!found)
      info("Keep these dashboard links private.");
    found = true;
    if (!i)
      printf("http://%s:%d/stats/%s/\n", field(settings, "ip"), stored_port(settings, "listen_port", 8080),
             key);
    else {
      printf("https://%s/stats/%s/\n", field(settings, "domain"), key);
      if (get(settings, "ip"))
        printf("https://%s/stats/%s/\n", field(settings, "ip"), key);
    }
  }
  if (!found)
    info("Run stats enable to publish a dashboard.");
}
// Keep the dashboard program and templates with the installed controller.
// This also lets an operator enable either dashboard after removing a checkout.
void package_dashboard(const char *app) {
  directory(app, 0755);
  directory(fmt("%s/bin", app), 0755);
  directory(fmt("%s/stats", app), 0755);
  if (same(source, app))
    return;
  bool installed = same(source, APP);
  char *build = fmt("%s/%s", source, installed ? "bin" : "build");
  if (!installed)
    lock_file(fmt("%s/.lock", build), LOCK_SH);
  copy_file(fmt("%s/mtproxy-stats", build), fmt("%s/bin/mtproxy-stats", app), 0755);
  const char *names[] = {"index.html", "dashboard.css", "dashboard.js", NULL};
  for (int i = 0; names[i]; i++)
    copy_file(fmt("%s/stats/%s", source, names[i]), fmt("%s/stats/%s", app, names[i]), 0644);
  if (same(app, APP)) {
    directory(APP "/systemd", 0755);
    copy_file(fmt("%s/systemd/%s", source, DASH), APP "/systemd/" DASH, 0644);
    copy_file(fmt("%s/systemd/%s", source, STANDALONE), APP "/systemd/" STANDALONE, 0644);
  }
}
void dashboard_unit(const char *unit) {
  copy_file(fmt("%s/systemd/%s", source, unit), fmt(UNIT "%s", unit), 0644);
}
void dashboard_ready(const char *etc) {
  int port = stored_port(json(fmt("%s/dashboard.json", etc)), "listen_port", 0);
  char *key = dashboard_key(fmt("%s/dashboard.key", etc));
  char *page = fmt("http://127.0.0.1:%d/stats/%s/", port, key), *url = fmt("%sdata.json", page);
  time_t end = time(NULL) + 8;
  do {
    checkpoint();
    char *html = fetch(page, 1), *data = html && strstr(html, "<title>") ? fetch(url, 4) : NULL;
    Json *doc = data ? json_tokener_parse(data) : NULL, *sources = get(doc, "sources");
    bool ok = get(sources, "native") && get(sources, "web") && get(sources, "relay");
    free(html);
    free(data);
    json_object_put(doc);
    if (ok)
      return;
    usleep(150000);
  } while (time(NULL) < end);
  fail("The dashboard did not return the expected page and source data.");
}
static int caddy_version(void) {
  char *s = output("caddy", "version");
  int a = 0, b = 0;
  if (*s == 'v')
    s++;
  return sscanf(s, "%d.%d", &a, &b) == 2 ? a * 100 + b : 0;
}
static void strip_block(char *text, const char *label) {
  char *start = fmt("# BEGIN MTProxy dashboard%s\n", label);
  char *stop = fmt("# END MTProxy dashboard%s", label);
  char *p = strstr(text, start);
  if (!p)
    return;
  char *q = strstr(p, stop);
  require(q, "Incomplete Caddy dashboard block.");
  while (p > text && p[-1] == ' ')
    p--;
  q += strlen(stop);
  if (*q == '\n')
    q++;
  memmove(p, q, strlen(q) + 1);
}
static void route(int relay_port, int dashboard, const char *ip, int version) {
  char *text = read_text(FRAGMENT);
  strip_block(text, " IP");
  strip_block(text, "");
  char *anchor = fmt("    reverse_proxy 127.0.0.1:%d {\n", relay_port), *block = strstr(text, anchor);
  require(block && !strstr(block + 1, anchor) && !strstr(text, "# BEGIN MTProxy dashboard"),
          "Expected one managed relay block in the Caddy fragment.");
  char *handler = fmt("    @mtproxy_stats path /stats /stats/*\n    %s @mtproxy_stats\n"
                      "    handle @mtproxy_stats {\n        reverse_proxy 127.0.0.1:%d\n    }\n",
                      version >= 208 ? "log_skip" : "skip_log", dashboard);
  char *extra =
      ip ? fmt("# BEGIN MTProxy dashboard IP\nhttps://%s {\n    tls {\n"
               "        issuer acme https://acme-v02.api.letsencrypt.org/directory {\n"
               "            profile shortlived\n            disable_tlsalpn_challenge\n        }\n    }\n"
               "%s    handle {\n        respond 404\n    }\n}\n# END MTProxy dashboard IP\n",
               ip, handler)
         : "";
  write_text(FRAGMENT,
             fmt("%.*s    # BEGIN MTProxy dashboard\n%s    # END MTProxy dashboard\n%s%s%s",
                 (int)(block - text), text, handler, block, block[strlen(block) - 1] == '\n' ? "" : "\n",
                 extra),
             0);
  validate_caddy(opt.live);
}
void stats(void) {
  if (same(opt.sub, "link")) {
    show_dashboard(NULL);
    return;
  }
  bool standalone = same(opt.sub, "enable-http") || !exists(CONFIG);
  const char *etc = standalone ? HTTP_ETC : ETC, *unit = standalone ? STANDALONE : DASH;
  const char *keyfile = fmt("%s/dashboard.key", etc), *path = fmt("%s/dashboard.json", etc);
  directory(etc, 0755);
  Json *settings = exists(path) ? json(path) : json_object_new_object();
  const char *ip = opt.ip ? opt.ip : get(settings, "ip") ? field(settings, "ip") : NULL;
  int old = stored_port(settings, "listen_port", 0);
  int port = opt.port ? opt.port : old ? old : standalone ? 8080 : 18182;
  int native = opt.native < 0 ? stored_port(settings, "native_port", 0) : opt.native;
  require(port != native, "Use different dashboard and native statistics ports.");
  if (old != port || !active(unit))
    require(free_port(port, standalone), "Dashboard port is busy.");
  if (standalone) {
    if (!ip)
      ip = detect_ip(true);
    if (!ip)
      ip = detect_ip(false);
    if (!ip)
      ip = "127.0.0.1";
    require(valid_ip(ip, false), "Invalid dashboard IPv4 address.");
    json_object_object_add(settings, "standalone_http", json_object_new_boolean(true));
  } else {
    opt.live = realpath(opt.live, NULL);
    syscheck(opt.live, "Active Caddyfile");
    require(strstr(read_text(opt.live), IMPORT), "The Caddyfile must import the WEB fragment.");
    int version = caddy_version();
    if (ip) {
      require(valid_ip(ip, true), "Invalid public IPv4 address.");
      if (version < 211 && opt.update) {
        caddy_package(true);
        version = caddy_version();
      }
      if (version < 211) {
        require(!get(settings, "ip"), "Existing IP TLS requires Caddy 2.11 or later.");
        info("IP TLS needs Caddy 2.11 or later. Enabling the domain route.");
        ip = NULL;
      }
    }
    Json *cfg = json(CONFIG);
    int admin = local_port(field(cfg, "admin_listen"));
    int web_port = port_number(setting("WEB_STATS_PORT"));
    require(native != web_port && native != admin, "Select a native port separate from the WEB listeners.");
    setstr(settings, "domain", field(cfg, "public_hostname"));
    json_object_object_add(settings, "web_port", json_object_new_int(web_port));
    json_object_object_add(settings, "relay_port", json_object_new_int(admin));
    route(local_port(field(cfg, "listen")), port, ip, version);
  }
  Json *address = ip ? json_object_new_string(ip) : NULL;
  json_object_object_add(settings, "ip", address);
  json_object_object_add(settings, "listen_port", json_object_new_int(port));
  json_object_object_add(settings, "native_port", native ? json_object_new_int(native) : NULL);
  char *key = opt.rotate || !exists(keyfile) ? random_key(32) : dashboard_key(keyfile);
  package_dashboard(standalone ? HTTP_APP : APP);
  dashboard_unit(unit);
  write_text(path, encode(settings), 0644);
  write_text(keyfile, fmt("%s\n", key), 0400);
  reload_units();
  manage(unit, "restart", true);
  dashboard_ready(etc);
  if (!standalone)
    reload_caddy();
  else
    info("Standalone HTTP exposes the URL key and data in cleartext.");
  show_dashboard(etc);
}

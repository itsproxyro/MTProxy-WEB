#include "relay.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const names[] = {"https", "https-lanes", "websocket", "websocket-lanes"};

const char *carrier_name(enum carrier carrier) {
  return names[carrier];
}

bool uses_lanes(enum carrier carrier) {
  return carrier == HTTPS_LANES || carrier == WEBSOCKET_LANES;
}

bool uses_websocket(enum carrier carrier) {
  return carrier == WEBSOCKET || carrier == WEBSOCKET_LANES;
}

static bool load_json(const char *path, char **data, struct mg_str *json) {
  size_t length = 0;
  bool valid = false;
  FILE *file = fopen(path, "rb");
  if (file != NULL) {
    *data = malloc(65537);
    if (*data != NULL) {
      length = fread(*data, 1, 65537, file);
      *json = mg_str_n(*data, length);
      int parsed = 0;
      int offset = mg_json_get(*json, "$", &parsed);
      valid = !ferror(file) && length <= 65536 && offset >= 0 && parsed > 1 &&
              (*data)[offset] == '{' && (size_t) (offset + parsed) <= length;
      for (size_t i = valid ? (size_t) (offset + parsed) : length; i < length; ++i) {
        if (!isspace((unsigned char) (*data)[i])) valid = false;
      }
    }
    fclose(file);
  }
  return valid;
}

static bool json_string(struct mg_str json, const char *path, char *out, size_t length) {
  int value_length = 0;
  int offset = mg_json_get(json, path, &value_length);
  if (offset == MG_JSON_NOT_FOUND) return true;
  if (offset < 0 || value_length < 2 || json.buf[offset] != '"') return false;
  char *value = mg_json_get_str(json, path);
  if (value == NULL) return false;
  bool valid = strlen(value) < length;
  if (valid) strcpy(out, value);
  free(value);
  return valid;
}

static bool session_limit(struct mg_str json, size_t *limit) {
  int length = 0;
  int offset = mg_json_get(json, "$.max_sessions", &length);
  *limit = DEFAULT_MAX_SESSIONS;
  if (offset == MG_JSON_NOT_FOUND) return true;
  if (offset < 0 || length < 1 || length > 4) return false;
  size_t value = 0;
  for (int i = 0; i < length; ++i) {
    unsigned char digit = (unsigned char) json.buf[offset + i];
    if (digit < '0' || digit > '9') return false;
    value = value * 10 + digit - '0';
  }
  if (value == 0 || value > MAX_SESSION_LIMIT) return false;
  *limit = value;
  return true;
}

static bool hostname_valid(const char *host) {
  size_t label = 0;
  bool dot = false;
  for (const char *ch = host; ; ++ch) {
    if (*ch == '.' || *ch == '\0') {
      if (label == 0 || label > 63 || ch[-1] == '-') return false;
      if (*ch == '\0') return dot;
      label = 0;
      dot = true;
    } else {
      if (!((*ch >= 'a' && *ch <= 'z') || (*ch >= '0' && *ch <= '9') ||
            (*ch == '-' && label > 0))) return false;
      ++label;
    }
  }
}

static bool format_base(char out[PREFIX_LEN + 3], const char *base) {
  if (*base == '\0') {
    strcpy(out, "/");
    return true;
  }
  bool first = true;
  for (const char *ch = base; *ch; ++ch) {
    unsigned char c = (unsigned char) *ch;
    if (isalnum(c)) first = false;
    else if (!first && c == '/') first = true;
    else if (first || (c != '-' && c != '_')) return false;
  }
  if (first) return false;
  snprintf(out, PREFIX_LEN + 3, "/%s/", base);
  return true;
}

static bool address(char out[ADDRESS_LEN], const char *input, const char *scheme) {
  const char *prefix = strstr(input, "://");
  const char *endpoint = input;
  if (prefix != NULL) {
    if (strcmp(scheme, "http") != 0 || prefix - input != 4 || memcmp(input, "http", 4) != 0) return false;
    endpoint = prefix + 3;
  }
  size_t host_length;
  const char *port;
  if (strncmp(endpoint, "127.", 4) == 0) {
    const char *colon = strchr(endpoint, ':');
    struct in_addr ip;
    char host[INET_ADDRSTRLEN];
    if (colon == NULL || (size_t) (colon - endpoint) >= sizeof(host)) return false;
    host_length = (size_t) (colon - endpoint);
    memcpy(host, endpoint, host_length);
    host[host_length] = '\0';
    if (inet_pton(AF_INET, host, &ip) != 1) return false;
    port = colon + 1;
  } else if (strncmp(endpoint, "[::1]:", 6) == 0) {
    host_length = 5;
    port = endpoint + 6;
  } else {
    return false;
  }
  char *end = NULL;
  if (!isdigit((unsigned char) *port)) return false;
  errno = 0;
  unsigned long value = strtoul(port, &end, 10);
  if (errno || *end != '\0' || value == 0 || value > 65535) return false;
  return snprintf(out, ADDRESS_LEN, "%s://%.*s:%lu", scheme, (int) host_length, endpoint, value) < ADDRESS_LEN;
}

static size_t read_secret(const char *value, unsigned char bytes[17]) {
  size_t length = strlen(value);
  if (length == 32 || (length == 34 && strncasecmp(value, "dd", 2) == 0)) {
    for (size_t i = 0; i < length; i += 2) {
      if (!isxdigit((unsigned char) value[i]) || !isxdigit((unsigned char) value[i + 1])) return 0;
      char hex[] = {value[i], value[i + 1], '\0'};
      bytes[i / 2] = (unsigned char) strtoul(hex, NULL, 16);
    }
    return length / 2;
  }
  if (length != 22 && length != 23) return 0;
  char canonical[24], decoded[18];
  size_t size = mg_base64url_decode(value, length, decoded, sizeof(decoded));
  if (size != 16 && size != 17) return 0;
  memcpy(bytes, decoded, size);
  base64url(bytes, size, canonical);
  return strcmp(value, canonical) == 0 && (size == 16 || bytes[0] == 0xdd) ? size : 0;
}

static bool load_profiles(struct config *config, const char *path) {
  struct mg_str json;
  char *data = NULL;
  bool valid = load_json(path, &data, &json);
  for (size_t i = 0; valid && i <= PROFILE_MAX; ++i) {
    int length = 0;
    char index[32];
    snprintf(index, sizeof(index), "$.profiles[%zu]", i);
    int offset = mg_json_get(json, index, &length);
    if (offset == MG_JSON_NOT_FOUND) break;
    if (offset < 0 || i == PROFILE_MAX || length < 2 || json.buf[offset] != '{') {
      valid = false;
      break;
    }
    struct mg_str object = mg_str_n(json.buf + offset, (size_t) length);
    char backend[ADDRESS_LEN] = "", stats[ADDRESS_LEN] = "", secret[64] = "", mode[24] = "https";
    struct profile *profile = &config->profiles[i];
    unsigned char bytes[17];
    size_t size = 0, carrier = 0;
    valid = json_string(object, "$.backend", backend, sizeof(backend)) &&
            json_string(object, "$.secret", secret, sizeof(secret)) &&
            json_string(object, "$.carrier_mode", mode, sizeof(mode)) &&
            json_string(object, "$.backend_stats", stats, sizeof(stats)) &&
            address(profile->backend, backend, "tcp") &&
            (!*stats || address(profile->backend_stats, stats, "http")) &&
            (size = read_secret(secret, bytes)) != 0;
    while (carrier < sizeof(names) / sizeof(*names) && strcmp(names[carrier], mode) != 0) ++carrier;
    if (carrier == sizeof(names) / sizeof(*names)) valid = false;
    if (valid) {
      profile->carrier = (enum carrier) carrier;
      bridge_capability(config, bytes, size, profile->capability);
      for (size_t j = 0; j < i; ++j) {
        if (strcmp(profile->capability, config->profiles[j].capability) == 0) valid = false;
      }
      ++config->profile_count;
    }
  }
  free(data);
  return valid && config->profile_count > 0;
}

bool load_config(struct config *config, const char *path, const char *profiles_override) {
  struct mg_str json;
  char *data = NULL;
  char listen[ADDRESS_LEN] = "127.0.0.1:8080", admin[ADDRESS_LEN] = "127.0.0.1:8081";
  char key_path[PATH_MAX] = "token.key", profiles[PATH_MAX] = "";
  char base[PREFIX_LEN + 1] = "", mode[16] = "legacy";
  char root[PATH_MAX] = "", upstream[ADDRESS_LEN] = "";
  bool valid = load_json(path, &data, &json) &&
      session_limit(json, &config->max_sessions) &&
      json_string(json, "$.public_hostname", config->hostname, sizeof(config->hostname)) &&
      json_string(json, "$.listen", listen, sizeof(listen)) &&
      json_string(json, "$.admin_listen", admin, sizeof(admin)) &&
      json_string(json, "$.token_key_file", key_path, sizeof(key_path)) &&
      json_string(json, "$.profiles_file", profiles, sizeof(profiles)) &&
      json_string(json, "$.base_path", base, sizeof(base)) &&
      json_string(json, "$.static_routes", mode, sizeof(mode)) &&
      json_string(json, "$.public_dir", root, sizeof(root)) &&
      json_string(json, "$.public_upstream", upstream, sizeof(upstream));
  free(data);
  if (!valid) return false;
  for (char *ch = config->hostname; *ch; ++ch) *ch = (char) tolower((unsigned char) *ch);
  if (!hostname_valid(config->hostname) || !format_base(config->base, base) ||
      !address(config->listen, listen, "http") || !address(config->admin_listen, admin, "http") ||
      strcmp(config->listen, config->admin_listen) == 0 || (*root == '\0') == (*upstream == '\0')) return false;
  if (strcmp(mode, "legacy") == 0) config->legacy_static = true;
  else if (strcmp(mode, "strict") != 0) return false;
  if (*root) {
    struct stat status;
    char index[PATH_MAX];
    if (realpath(root, config->public_dir) == NULL ||
        snprintf(index, sizeof(index), "%s/index.html", config->public_dir) >= (int) sizeof(index) ||
        stat(index, &status) != 0 || !S_ISREG(status.st_mode) || access(index, R_OK) != 0) return false;
  } else if (!address(config->public_upstream, upstream, "http")) {
    return false;
  }
  FILE *key = fopen(key_path, "rb");
  if (key == NULL) return false;
  valid = fread(config->token_key, 1, KEY_LEN, key) == KEY_LEN && fgetc(key) == EOF && !ferror(key);
  fclose(key);
  if (!valid || !configure_auth(config) || !load_profiles(config, profiles_override ? profiles_override : profiles)) return false;
  const char *listen_suffix = strchr(config->listen, ':');
  const char *admin_suffix = strchr(config->admin_listen, ':');
  for (size_t i = 0; i < config->profile_count; ++i) {
    const char *backend = strchr(config->profiles[i].backend, ':');
    const char *stats = strchr(config->profiles[i].backend_stats, ':');
    if (strcmp(backend, listen_suffix) == 0 || strcmp(backend, admin_suffix) == 0 ||
        (stats && (strcmp(stats, listen_suffix) == 0 || strcmp(stats, admin_suffix) == 0 ||
                   strcmp(stats, backend) == 0))) {
      return false;
    }
  }
  return config->public_upstream[0] == '\0' ||
         (strcmp(config->public_upstream, config->listen) != 0 &&
          strcmp(config->public_upstream, config->admin_listen) != 0);
}

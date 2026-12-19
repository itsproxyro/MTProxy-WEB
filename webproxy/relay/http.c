#include "relay.h"

#include <inttypes.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>

static time_t process_started;

static volatile sig_atomic_t stopping;
static const unsigned char bridge_script[] = {
#include "bridge.inc"
};

static bool string_eq(struct mg_str value, const char *literal) {
  return value.len == strlen(literal) && memcmp(value.buf, literal, value.len) == 0;
}

static struct mg_str trim(struct mg_str value) {
  while (value.len && (value.buf[0] == ' ' || value.buf[0] == '\t')) {
    ++value.buf;
    --value.len;
  }
  while (value.len && (value.buf[value.len - 1] == ' ' || value.buf[value.len - 1] == '\t')) --value.len;
  return value;
}

static struct mg_str get_header(struct mg_http_message *request, const char *name) {
  struct mg_str *value = mg_http_get_header(request, name);
  return value ? *value : mg_str_n(NULL, 0);
}

static size_t headers_named(struct mg_http_message *request, const char *name) {
  size_t count = 0;
  for (size_t i = 0; i < MG_MAX_HTTP_HEADERS && request->headers[i].name.len; ++i) {
    if (mg_strcasecmp(request->headers[i].name, mg_str(name)) == 0) ++count;
  }
  return count;
}

static bool decimal(struct mg_str value, uint64_t *number) {
  if (value.len == 0 || (value.len > 1 && value.buf[0] == '0')) return false;
  uint64_t result = 0;
  for (size_t i = 0; i < value.len; ++i) {
    unsigned digit = (unsigned char) value.buf[i] - (unsigned) '0';
    if (digit > 9 || result > (UINT64_MAX - digit) / 10) return false;
    result = result * 10 + digit;
  }
  *number = result;
  return true;
}

static struct mg_str bearer(struct mg_http_message *request) {
  struct mg_str value = get_header(request, "Authorization");
  if (value.len == 7 + TOKEN_LEN && memcmp(value.buf, "Bearer ", 7) == 0) {
    return mg_str_n(value.buf + 7, TOKEN_LEN);
  }
  return mg_str_n(NULL, 0);
}

static struct mg_str ws_token(struct mg_str protocol, uint32_t *id) {
  static const char multiplexed[] = "tproxy-v1.", lane[] = "tproxy-lane-v1.";
  const size_t a = sizeof(multiplexed) - 1, b = sizeof(lane) - 1;
  *id = 0;
  if (protocol.len == a + TOKEN_LEN && memcmp(protocol.buf, multiplexed, a) == 0) {
    return mg_str_n(protocol.buf + a, TOKEN_LEN);
  }
  if (protocol.len > b + TOKEN_LEN + 1 && memcmp(protocol.buf, lane, b) == 0 &&
      protocol.buf[b + TOKEN_LEN] == '.') {
    uint64_t number = 0;
    if (decimal(mg_str_n(protocol.buf + b + TOKEN_LEN + 1, protocol.len - b - TOKEN_LEN - 1), &number) &&
        number > 0 && number <= 0x00ffffff) {
      *id = (uint32_t) number;
      return mg_str_n(protocol.buf + b, TOKEN_LEN);
    }
  }
  return mg_str_n(NULL, 0);
}

static struct profile *bridge_profile(struct config *config, struct mg_http_message *request) {
  if (!string_eq(request->method, "GET") || !string_eq(request->uri, config->base) ||
      request->query.len != TOKEN_LEN + 7 || memcmp(request->query.buf, "bridge=", 7) != 0) return NULL;
  for (size_t i = 0; i < config->profile_count; ++i) {
    if (CRYPTO_memcmp(request->query.buf + 7, config->profiles[i].capability, TOKEN_LEN) == 0) {
      return &config->profiles[i];
    }
  }
  return NULL;
}

static bool canonical_host(const struct config *config, struct mg_http_message *request) {
  char name[HOST_LEN + 5];
  snprintf(name, sizeof(name), "%s:443", config->hostname);
  struct mg_str host = get_header(request, "Host");
  return headers_named(request, "Host") == 1 &&
      (!mg_strcasecmp(host, mg_str(config->hostname)) || !mg_strcasecmp(host, mg_str(name)));
}

static const char *status_reason(int status) {
  switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 304: return "Not Modified";
    case 308: return "Permanent Redirect";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Content Too Large";
    case 431: return "Request Header Fields Too Large";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "Response";
  }
}

static void reply_headers(struct mg_connection *connection, int status, const char *extra, size_t size) {
  connection->pfn_data = connection;
  mg_printf(connection, "HTTP/1.1 %d %s\r\nConnection: close\r\nCache-Control: no-store, no-transform\r\n%s",
            status, status_reason(status), extra ? extra : "");
  if (status != 204 && status != 304) mg_printf(connection, "Content-Length: %lu\r\n", (unsigned long) size);
  mg_send(connection, "\r\n", 2);
}

void http_reply(struct mg_connection *connection, int status, const char *extra,
                const void *body, size_t size) {
  reply_headers(connection, status, extra, size);
  if (size && !mg_send(connection, body, size)) connection->is_closing = 1;
  connection->is_draining = 1;
}

void not_found(struct mg_connection *connection) {
  static const char body[] = "404 page not found\n";
  http_reply(connection, 404, "Content-Type: text/plain; charset=utf-8\r\n", body, sizeof(body) - 1);
}

void retry_later(struct mg_connection *connection) {
  http_reply(connection, 503, "Retry-After: 1\r\n", NULL, 0);
}

static void serve_bridge(struct peer *peer, struct profile *profile) {
  struct bootstrap *item;
  unsigned char random[18];
  if (RAND_bytes(random, sizeof(random)) != 1 || !(item = issue_bootstrap(peer->relay, profile))) {
    retry_later(peer->connection);
    return;
  }
  char nonce[25], headers[2048], entry[1024], affinity[32] = "";
  const struct config *config = &peer->relay->config;
  if (config->workers > 1) snprintf(affinity, sizeof(affinity), WORKER_PREFIX "%zu", peer->relay->worker_id);
  base64url(random, sizeof(random), nonce);
  snprintf(headers, sizeof(headers),
      "Content-Type: text/html; charset=utf-8\r\n"
      "Referrer-Policy: no-referrer\r\nX-Content-Type-Options: nosniff\r\nX-DNS-Prefetch-Control: off\r\n"
      "Permissions-Policy: accelerometer=(), autoplay=(), camera=(), clipboard-read=(), clipboard-write=(), "
      "display-capture=(), encrypted-media=(), fullscreen=(), geolocation=(), gyroscope=(), hid=(), "
      "idle-detection=(), magnetometer=(), microphone=(), midi=(), payment=(), picture-in-picture=(), "
      "publickey-credentials-create=(), publickey-credentials-get=(), screen-wake-lock=(), serial=(), usb=(), "
      "web-share=(), xr-spatial-tracking=()\r\n"
      "Content-Security-Policy: default-src 'none'; base-uri 'none'; child-src 'none'; connect-src 'self' wss://%s; "
      "font-src 'none'; form-action 'none'; frame-ancestors http://127.0.0.1:*; frame-src 'none'; "
      "img-src 'none'; manifest-src 'none'; media-src 'none'; object-src 'none'; script-src 'nonce-%s'; "
      "style-src 'none'; worker-src 'none'; sandbox allow-same-origin allow-scripts\r\n",
      config->hostname, nonce);
  int entry_size = snprintf(entry, sizeof(entry), "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
      "<title>Telegram Web Proxy</title></head><body><script data-cfasync=\"false\" nonce=\"%s\">"
      "const relayBase=\"https://%s%s%s\",bootstrap=\"%s\",carrierMode=\"%s\";\n",
      nonce, config->hostname, affinity, config->base, item->token, carrier_name(profile->carrier));
  if (entry_size < 0 || (size_t)entry_size >= sizeof(entry)) {
    retry_later(peer->connection);
    return;
  }
  static const char suffix[] = "</script></body></html>";
  size_t size = (size_t) entry_size + sizeof(bridge_script) + sizeof(suffix) - 1;
  struct mg_connection *connection = peer->connection;
  if (!mg_iobuf_resize(&connection->send, connection->send.len + size + sizeof(headers) + 256)) {
    retry_later(connection);
    return;
  }
  reply_headers(connection, 200, headers, size);
  if (!mg_send(connection, entry, (size_t) entry_size) ||
      !mg_send(connection, bridge_script, sizeof(bridge_script)) ||
      !mg_send(connection, suffix, sizeof(suffix) - 1)) connection->is_closing = 1;
  connection->is_draining = 1;
}

static bool binary_body(struct mg_http_message *request) {
  return headers_named(request, "Content-Type") == 1 &&
         string_eq(get_header(request, "Content-Type"), "application/octet-stream");
}

static bool empty_body(struct mg_http_message *request) {
  return request->body.len == 0 && headers_named(request, "Content-Type") == 0;
}

static void session_request(struct peer *peer, struct mg_http_message *request,
                            struct mg_str token, enum token_kind kind) {
  struct relay *relay = peer->relay;
  struct mg_connection *connection = peer->connection;
  static const unsigned char hello[] = {HELLO, 0, 0, 0, 0, 0, 0, 1, 1};
  static const unsigned char welcome[] = {WELCOME, 0, 0, 0, 0, 0, 0, 0};
  if (kind == SESSION && string_eq(request->method, "DELETE") && empty_body(request)) {
    struct session *session = find_session(relay, token);
    if (session) close_session(session);
    http_reply(connection, 204, NULL, NULL, 0);
    return;
  }
  if (kind == BOOTSTRAP && request->body.len > 64) {
    ++relay->body_limit;
    not_found(connection);
    return;
  }
  if (kind == BOOTSTRAP && string_eq(request->method, "POST") && binary_body(request) &&
      request->body.len == sizeof(hello) && memcmp(request->body.buf, hello, sizeof(hello)) == 0) {
    struct bootstrap *item = find_bootstrap(relay, token);
    if (item != NULL && (!item->consumed || item->session)) {
      struct session *session = create_session(relay, item);
      if (session == NULL) {
        retry_later(connection);
      } else {
        char header[192];
        snprintf(header, sizeof(header), "Content-Type: application/octet-stream\r\nX-Session-Token: %s\r\n"
                 "X-Down-Cursor: 0\r\nX-Carrier-Mode: %s\r\n", session->token,
                 carrier_name(session->profile->carrier));
        http_reply(connection, 200, header, welcome, sizeof(welcome));
      }
      return;
    }
    ++relay->token_inactive;
  } else {
    ++relay->hello_rejected;
  }
  not_found(connection);
}

static bool lane_header(struct mg_http_message *request, struct session *session, uint32_t *id) {
  struct mg_str lane = get_header(request, "X-Lane-ID");
  uint64_t number = 0;
  if (!uses_lanes(session->profile->carrier)) return headers_named(request, "X-Lane-ID") == 0;
  if (headers_named(request, "X-Lane-ID") != 1 || !decimal(lane, &number) || number > 0x00ffffff) return false;
  *id = (uint32_t) number;
  return true;
}

static void up_request(struct peer *peer, struct mg_http_message *request, struct session *session) {
  uint64_t sequence = 0;
  uint32_t id = 0;
  if (!binary_body(request) || headers_named(request, "X-Up-Seq") != 1 ||
      !decimal(get_header(request, "X-Up-Seq"), &sequence) || sequence == 0 ||
      !lane_header(request, session, &id)) {
    not_found(peer->connection);
    return;
  }
  struct stream *stream = id ? find_stream(session, id) : NULL;
  struct flow *flow = id ? (stream ? &stream->flow : NULL) : &session->main;
  if (!flow && request->body.len && (unsigned char) request->body.buf[0] != OPEN) {
    if (apply_batch(session, request->body, true, id, false) != BATCH_OK) {
      not_found(peer->connection);
      return;
    }
    char header[72];
    snprintf(header, sizeof(header), "X-Up-Ack: %" PRIu64 "\r\n", sequence);
    http_reply(peer->connection, 204, header, NULL, 0);
    return;
  }
  uint64_t committed = flow ? flow->up_seq : 0;
  unsigned char fingerprint[32];
  digest(request->body, fingerprint);
  if (flow && sequence == committed) {
    if (CRYPTO_memcmp(fingerprint, flow->last_up, sizeof(fingerprint)) != 0) {
      not_found(peer->connection);
      return;
    }
  } else if (committed != UINT64_MAX && sequence == committed + 1) {
    enum batch_result result = apply_batch(session, request->body,
        uses_lanes(session->profile->carrier), id, id && (!stream || (!stream->opened && !stream->closed)));
    if (result == BATCH_BLOCKED) {
      retry_later(peer->connection);
      return;
    }
    if (result != BATCH_OK || session->closing) {
      not_found(peer->connection);
      return;
    }
    if (flow == NULL) {
      stream = find_stream(session, id);
      if (stream == NULL) {
        retry_later(peer->connection);
        return;
      }
      flow = &stream->flow;
    }
    flow->up_seq = sequence;
    memcpy(flow->last_up, fingerprint, sizeof(fingerprint));
  } else {
    not_found(peer->connection);
    return;
  }
  char header[72];
  snprintf(header, sizeof(header), "X-Up-Ack: %" PRIu64 "\r\n", sequence);
  http_reply(peer->connection, 204, header, NULL, 0);
}

static void down_request(struct peer *peer, struct mg_http_message *request, struct session *session) {
  uint32_t id = 0;
  uint64_t cursor = 0;
  if (!empty_body(request) || headers_named(request, "X-Down-Cursor") != 1 ||
      !decimal(get_header(request, "X-Down-Cursor"), &cursor) || !lane_header(request, session, &id)) {
    not_found(peer->connection);
    return;
  }
  struct stream *stream = id ? find_stream(session, id) : NULL;
  if (id && stream == NULL) {
    char header[112];
    snprintf(header, sizeof(header), "X-Down-Cursor: %" PRIu64 "\r\nX-Lane-Closed: 1\r\n", cursor);
    http_reply(peer->connection, 204, header, NULL, 0);
    return;
  }
  send_down(peer, session, stream ? &stream->flow : &session->main, stream, cursor);
}

static bool upgrade_header(struct mg_http_message *request, const char *wanted) {
  struct mg_str value = get_header(request, "Connection");
  while (value.len) {
    const char *comma = memchr(value.buf, ',', value.len);
    size_t length = comma ? (size_t) (comma - value.buf) : value.len;
    if (mg_strcasecmp(trim(mg_str_n(value.buf, length)), mg_str(wanted)) == 0) return true;
    if (!comma) break;
    value.len -= length + 1;
    value.buf += length + 1;
  }
  return false;
}

static bool websocket_headers(struct mg_http_message *request) {
  char key[19], canonical[25];
  struct mg_str supplied = get_header(request, "Sec-WebSocket-Key");
  return string_eq(request->method, "GET") && request->body.len == 0 &&
      string_eq(request->proto, "HTTP/1.1") &&
      headers_named(request, "Upgrade") == 1 && headers_named(request, "Sec-WebSocket-Key") == 1 &&
      headers_named(request, "Sec-WebSocket-Version") == 1 &&
      mg_strcasecmp(get_header(request, "Upgrade"), mg_str("websocket")) == 0 &&
      upgrade_header(request, "Upgrade") &&
      string_eq(get_header(request, "Sec-WebSocket-Version"), "13") &&
      supplied.len == 24 && mg_base64_decode(supplied.buf, supplied.len, key, sizeof(key)) == 16 &&
      mg_base64_encode((const unsigned char *) key, 16, canonical, sizeof(canonical)) == 24 &&
      string_eq(supplied, canonical);
}

static void websocket_request(struct peer *peer, struct mg_http_message *request,
                              struct mg_str token, uint32_t id) {
  struct session *session = find_session(peer->relay, token);
  if (!session || !uses_websocket(session->profile->carrier) ||
      (session->profile->carrier == WEBSOCKET_LANES) != (id != 0)) {
    ++peer->relay->ws_bad_session;
    if (!session) ++peer->relay->token_inactive;
    not_found(peer->connection);
    return;
  }
  if (!websocket_headers(request)) {
    ++peer->relay->ws_bad_headers;
    not_found(peer->connection);
    return;
  }
  struct stream *stream = id ? find_stream(session, id) : NULL;
  if (stream || (id && closed_id(session, id))) {
    ++peer->relay->ws_busy;
    not_found(peer->connection);
    return;
  }
  if (id) {
    if (session->stream_records >= STREAMS_MAX) {
      ++peer->relay->streams_rejected;
      retry_later(peer->connection);
      return;
    }
    stream = new_stream(session, id);
    if (!stream) {
      retry_later(peer->connection);
      return;
    }
  }
  struct flow *flow = stream ? &stream->flow : &session->main;
  if (flow->socket) {
    ++peer->relay->ws_busy;
    not_found(peer->connection);
    return;
  }
  ++peer->relay->ws_active;
  peer->web_socket = true;
  peer->session = session;
  peer->stream = stream;
  peer->flow = flow;
  flow->socket = peer;
  peer->last_ws = session->activity = mg_millis();
  peer->ping_at = peer->last_ws + POLL_MS;
  mg_ws_upgrade(peer->connection, request, "Cache-Control: no-store, no-transform\r\n");
  if (peer->connection->is_websocket) ++peer->relay->ws_upgrades;
}

static enum batch_result receive_ws(struct peer *peer, struct mg_str data) {
  struct stream *stream = peer->stream;
  return apply_batch(peer->session, data, stream != NULL, stream ? stream->id : 0,
                     stream && !stream->opened);
}

void release_ws_wait(struct peer *peer) {
  if (!peer->ws_wait.len) return;
  if (peer->session) peer->session->ws_waiting -= peer->ws_wait.len;
  peer->relay->ws_waiting -= peer->ws_wait.len;
  mg_iobuf_free(&peer->ws_wait);
}

static void reject_ws(struct peer *peer) {
  ++peer->relay->ws_rejected;
  release_ws_wait(peer);
  detach_peer(peer);
  mg_ws_send(peer->connection, "", 0, WEBSOCKET_OP_CLOSE);
  peer->connection->is_draining = 1;
}

static void apply_ws(struct peer *peer, struct mg_ws_message *message) {
  struct session *session = peer->session;
  if (!session || peer->connection->is_draining || peer->connection->is_closing) return;
  peer->last_ws = session->activity = mg_millis();
  if ((message->flags & 15) != WEBSOCKET_OP_BINARY || !message->data.len) {
    reject_ws(peer);
    return;
  }
  size_t size = message->data.len;
  enum batch_result result = receive_ws(peer, message->data);
  if (result == BATCH_OK) return;
  // The parser stops at this message boundary until retry_ws resumes it.
  if (result == BATCH_BAD || peer->ws_wait.len || size > BATCH_MAX ||
      size > SESSION_BYTES_MAX - session->ws_waiting ||
      size > RELAY_BYTES_MAX / 4 - peer->relay->ws_waiting ||
      mg_iobuf_add(&peer->ws_wait, 0, message->data.buf, size) != size) {
    reject_ws(peer);
    return;
  }
  ++peer->relay->ws_pauses;
  peer->ws_wait_until = peer->last_ws + 30000;
  peer->ws_retry_at = peer->last_ws + 10;
  session->ws_waiting += size;
  peer->relay->ws_waiting += size;
  peer->connection->is_full = 1;
}

static void retry_ws(struct peer *peer, uint64_t now) {
  if (peer->session == NULL || now >= peer->ws_wait_until) {
    ++peer->relay->ws_wait_timeouts;
    reject_ws(peer);
    return;
  }
  if (now < peer->ws_retry_at) return;
  peer->ws_retry_at = now + 10;
  enum batch_result result = receive_ws(peer, mg_str_n((const char *) peer->ws_wait.buf, peer->ws_wait.len));
  if (result == BATCH_OK) {
    release_ws_wait(peer);
    peer->connection->is_full = 0;
  } else if (result == BATCH_BAD) {
    reject_ws(peer);
  }
}

static bool under_root(const struct config *config, const char *path) {
  size_t length = strlen(config->public_dir);
  return strncmp(path, config->public_dir, length) == 0 && (length == 1 || path[length] == '/');
}

static void public_static(struct peer *peer, struct mg_http_message *request) {
  const struct config *config = &peer->relay->config;
  if (!string_eq(request->method, "GET") && !string_eq(request->method, "HEAD")) {
    http_reply(peer->connection, 405, "Allow: GET, HEAD\r\n", NULL, 0);
    return;
  }
  char relative[PATH_MAX], path[PATH_MAX], real[PATH_MAX];
  int length = mg_url_decode(request->uri.buf, request->uri.len, relative, sizeof(relative), false);
  bool found = length > 0 && relative[0] == '/' && relative[1] != '/' && strlen(relative) == (size_t) length &&
               strchr(relative, '\\') == NULL && strpbrk(relative, "\r\n") == NULL;
  for (const char *name = relative; found && (name = strchr(name, '/')); ++name) {
    if (name[1] == '.') found = false;
  }
  if (!found) {
    not_found(peer->connection);
    return;
  }
  const char *index = relative[length - 1] == '/' ? "index.html" : "";
  if (config->legacy_static && strcmp(relative, "/favicon.ico") == 0) {
    if (snprintf(path, sizeof(path), "%s/favicon.svg", config->public_dir) >= (int) sizeof(path)) {
      not_found(peer->connection);
      return;
    }
  } else if (snprintf(path, sizeof(path), "%s%s%s", config->public_dir, relative, index) >= (int) sizeof(path)) {
    not_found(peer->connection);
    return;
  }
  struct stat status;
  if (!*index && realpath(path, real) != NULL && under_root(config, real) &&
      stat(real, &status) == 0 && S_ISDIR(status.st_mode)) {
    char header[HEADER_MAX + 32];
    int written = snprintf(header, sizeof(header), "Location: %.*s/%s%.*s\r\n",
                           (int) request->uri.len, request->uri.buf, request->query.len ? "?" : "",
                           (int) request->query.len, request->query.buf ? request->query.buf : "");
    if (written > 0 && (size_t) written < sizeof(header)) http_reply(peer->connection, 308, header, NULL, 0);
    else not_found(peer->connection);
    return;
  }
  found = realpath(path, real) != NULL && stat(real, &status) == 0 && S_ISREG(status.st_mode);
  if (!found && config->legacy_static && !*index && strchr(relative, '.') == NULL) {
    int appended = snprintf(path, sizeof(path), "%s%s.html", config->public_dir, relative);
    found = appended > 0 && appended < (int) sizeof(path) &&
            realpath(path, real) != NULL && stat(real, &status) == 0 && S_ISREG(status.st_mode);
  }
  if (found && under_root(config, real)) {
    const struct mg_http_serve_opts options = {.mime_types = "woff=font/woff,woff2=font/woff2,webp=image/webp"};
    mg_http_serve_file(peer->connection, request, real, &options);
  } else {
    not_found(peer->connection);
  }
}

static bool forward_header(struct mg_str name) {
  static const char *const excluded[] = {
    "Connection", "Content-Length", "Transfer-Encoding", "Keep-Alive", "Upgrade", "Trailer", "TE",
    "Proxy-Authorization", "Proxy-Authenticate", "Proxy-Connection", "Expect"
  };
  for (size_t i = 0; i < sizeof(excluded) / sizeof(*excluded); ++i) {
    if (mg_strcasecmp(name, mg_str(excluded[i])) == 0) return false;
  }
  return true;
}

static bool nominated_header(struct mg_str connection, struct mg_str name) {
  while (connection.len) {
    const char *comma = memchr(connection.buf, ',', connection.len);
    size_t length = comma ? (size_t) (comma - connection.buf) : connection.len;
    if (mg_strcasecmp(name, trim(mg_str_n(connection.buf, length))) == 0) return true;
    if (!comma) break;
    connection.len -= length + 1;
    connection.buf += length + 1;
  }
  return false;
}

static void copy_headers(struct mg_connection *connection, struct mg_http_message *message) {
  struct mg_str hop = get_header(message, "Connection");
  for (size_t i = 0; i < MG_MAX_HTTP_HEADERS && message->headers[i].name.len; ++i) {
    struct mg_http_header *header = &message->headers[i];
    if (forward_header(header->name) && !nominated_header(hop, header->name)) {
      mg_printf(connection, "%.*s: %.*s\r\n", (int) header->name.len, header->name.buf,
                (int) header->value.len, header->value.buf);
    }
  }
}

static void pipe_bytes(struct mg_connection *from, struct mg_connection *to, bool finish) {
  size_t room = to->send.len >= CHUNK_MAX ? 0 : CHUNK_MAX - to->send.len;
  size_t size = from->recv.len;
  if (!finish && size > room) size = room;
  if (size && !mg_send(to, from->recv.buf, size)) {
    from->is_closing = to->is_closing = 1;
    return;
  }
  mg_iobuf_del(&from->recv, 0, size);
  from->is_full = from->recv.len != 0 || to->send.len >= CHUNK_MAX;
}

static void read_origin(struct peer *peer, bool finish) {
  struct mg_connection *origin = peer->origin, *client = peer->connection;
  if (!peer->origin_replied && origin->recv.len) {
    struct mg_http_message response;
    int parsed = mg_http_parse((const char *) origin->recv.buf, origin->recv.len, &response);
    if (parsed < 0 || (parsed == 0 && origin->recv.len > HEADER_MAX)) {
      origin->is_closing = 1;
      return;
    }
    if (!parsed) return;
    peer->origin_replied = true;
    if (peer->upgrading && mg_http_status(&response) == 101) {
      peer->tunnel = true;
      client->pfn = NULL;
      pipe_bytes(client, origin, false);
    }
  }
  if (peer->origin_replied) pipe_bytes(origin, client, finish);
}

static void origin_event(struct mg_connection *origin, int event, void *data) {
  (void) data;
  struct peer *peer = origin->fn_data;
  if (peer == NULL) return;
  struct mg_connection *client = peer->connection;
  if (event == MG_EV_READ) {
    peer->until = mg_millis() + IDLE_MS;
    read_origin(peer, false);
  } else if (event == MG_EV_WRITE && peer->tunnel) {
    peer->until = mg_millis() + IDLE_MS;
    pipe_bytes(client, origin, false);
  } else if (event == MG_EV_CLOSE) {
    read_origin(peer, true);
    peer->origin = NULL;
    if (peer->origin_replied) client->is_draining = 1;
    else http_reply(client, 502, NULL, NULL, 0);
  }
}

static void public_origin(struct peer *peer, struct mg_http_message *request) {
  struct mg_connection *origin = mg_connect(&peer->relay->mgr,
      peer->relay->config.public_upstream, origin_event, peer);
  if (!origin) {
    http_reply(peer->connection, 502, NULL, NULL, 0);
    return;
  }
  peer->origin = origin;
  peer->until = mg_millis() + 30000;
  peer->upgrading = websocket_headers(request);
  peer->connection->pfn_data = peer;
  mg_printf(origin, "%.*s %.*s", (int) request->method.len, request->method.buf,
            (int) request->uri.len, request->uri.buf);
  if (request->query.len) mg_printf(origin, "?%.*s", (int) request->query.len, request->query.buf);
  mg_printf(origin, " HTTP/1.1\r\nConnection: %s\r\nContent-Length: %lu\r\n",
            peer->upgrading ? "Upgrade" : "close", (unsigned long) request->body.len);
  if (peer->upgrading) mg_send(origin, "Upgrade: websocket\r\n", 20);
  copy_headers(origin, request);
  mg_send(origin, "\r\n", 2);
  if (request->body.len) mg_send(origin, request->body.buf, request->body.len);
}

static void public_request(struct peer *peer, struct mg_http_message *request) {
  struct config *config = &peer->relay->config;
  struct mg_connection *connection = peer->connection;
  struct relay *relay = peer->relay;
  struct profile *bridge = bridge_profile(config, request);
  if (request->query.len && memmem(request->query.buf, request->query.len, "bridge=", 7)) {
    ++relay->bridge_attempts;
    if (!bridge) {
      if (!string_eq(request->method, "GET") || !string_eq(request->uri, config->base) ||
          request->query.len != TOKEN_LEN + 7 || memcmp(request->query.buf, "bridge=", 7))
        ++relay->bridge_shape;
      else ++relay->bridge_mismatch;
    }
  }
  struct mg_str auth = bearer(request);
  enum token_kind kind = classify_token(config, auth, false);
  const struct mg_str protocol = get_header(request, "Sec-WebSocket-Protocol");
  uint32_t ws_id = 0;
  struct mg_str ws = ws_token(protocol, &ws_id);
  enum token_kind ws_kind = classify_token(config, ws, false);
  if (!bridge && kind == EXTERNAL && ws_kind == EXTERNAL) {
    if ((auth.len || protocol.len || headers_named(request, "Authorization")) &&
        request->uri.len >= strlen(config->base) + 7 &&
        !memcmp(request->uri.buf, config->base, strlen(config->base)) &&
        !memcmp(request->uri.buf + strlen(config->base), "api/v1/", 7)) ++relay->token_invalid;
    if (sensitive_metadata(config, request)) not_found(connection);
    else if (config->public_upstream[0]) public_origin(peer, request);
    else public_static(peer, request);
    return;
  }
#if MG_MAX_HTTP_HEADERS > 30
  if (request->headers[30].name.len) ++peer->relay->headers_over_30;
#endif
  if (!canonical_host(config, request)) {
    ++relay->host_rejected;
    not_found(connection);
    return;
  }
  if (bridge) {
    serve_bridge(peer, bridge);
    return;
  }
  size_t base = strlen(config->base);
  if (request->query.len || request->uri.len < base ||
      memcmp(request->uri.buf, config->base, base) != 0 ||
      headers_named(request, "Authorization") > 1 || headers_named(request, "Sec-WebSocket-Protocol") > 1) {
    not_found(connection);
    return;
  }
  struct mg_str route = mg_str_n(request->uri.buf + base, request->uri.len - base);
  if (ws_kind == SESSION && string_eq(route, "api/v1/ws")) {
    websocket_request(peer, request, ws, ws_id);
    if (!connection->is_websocket) ++peer->relay->ws_handshake_rejected;
  } else if (kind != EXTERNAL && headers_named(request, "Cookie") == 0) {
    if (kind == BOOTSTRAP && string_eq(route, "api/v1/diagnostic") &&
        string_eq(request->method, "POST") && empty_body(request)) {
      struct bootstrap *item = find_bootstrap(relay, auth);
      struct mg_str code = get_header(request, "X-Bridge-Error");
      if (!item || item->reported || item->consumed || headers_named(request, "X-Bridge-Error") != 1) {
        not_found(connection);
        return;
      }
      if (string_eq(code, "missing")) ++relay->js_missing;
      else if (string_eq(code, "timeout")) ++relay->js_timeout;
      else if (string_eq(code, "error")) ++relay->js_error;
      else { not_found(connection); return; }
      item->reported = true;
      http_reply(connection, 204, NULL, NULL, 0);
      return;
    }
    if (string_eq(route, "api/v1/session")) {
      session_request(peer, request, auth, kind);
      return;
    }
    struct session *session = kind == SESSION ? find_session(peer->relay, auth) : NULL;
    if (!session) ++relay->token_inactive;
    if (session && !uses_websocket(session->profile->carrier) && string_eq(request->method, "POST")) {
      session->activity = mg_millis();
      if (string_eq(route, "api/v1/up")) {
        up_request(peer, request, session);
        return;
      }
      if (string_eq(route, "api/v1/down")) {
        down_request(peer, request, session);
        return;
      }
    }
    not_found(connection);
  } else {
    if (headers_named(request, "Cookie")) ++relay->cookie_rejected;
    not_found(connection);
  }
}

// These are completed upstream RPC connections reported by MTProxy.
static bool positive_stat(struct mg_str report, const char *name) {
  size_t name_length = strlen(name);
  while (report.len) {
    char *newline = memchr(report.buf, '\n', report.len);
    size_t length = newline ? (size_t) (newline - report.buf) : report.len;
    if (length > name_length && report.buf[name_length] == '\t' &&
        memcmp(report.buf, name, name_length) == 0) {
      uint64_t value;
      return decimal(mg_str_n(report.buf + name_length + 1, length - name_length - 1), &value) && value > 0;
    }
    if (!newline) break;
    report.len -= length + 1;
    report.buf = newline + 1;
  }
  return false;
}

static void probe_backend_event(struct mg_connection *connection, int event, void *data) {
  (void) data;
  struct readiness_probe *probe = connection->fn_data;
  if (event == MG_EV_CONNECT) {
    probe->ready_until = mg_millis() + 5000;
    connection->is_closing = 1;
  } else if (event == MG_EV_ERROR) {
    probe->ready_until = 0;
  } else if (event == MG_EV_CLOSE) {
    probe->connection = NULL;
  }
}

static void probe_stats_event(struct mg_connection *connection, int event, void *data) {
  struct readiness_probe *probe = connection->fn_data;
  if (event == MG_EV_CONNECT) {
    mg_printf(connection, "GET /stats HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
              probe->profile->backend_stats + strlen("http://"));
  } else if (event == MG_EV_READ && connection->recv.len > 65536) {
    connection->is_closing = 1;
  } else if (event == MG_EV_HTTP_MSG) {
    struct mg_http_message *response = data;
    if (connection->is_closing) return;
    connection->is_closing = 1;
    if (response->body.len <= 65536 && mg_http_status(response) == 200 &&
        positive_stat(response->body, "total_ready_outbound_connections") &&
        positive_stat(response->body, "total_ready_targets")) {
      probe->connection = mg_connect(connection->mgr, probe->profile->backend, probe_backend_event, probe);
      if (!probe->connection) probe->ready_until = 0;
    }
  } else if (event == MG_EV_CLOSE && probe->connection == connection) {
    probe->connection = NULL;
    probe->ready_until = 0;
  }
}

static void poll_readiness(struct relay *relay) {
  uint64_t now = mg_millis();
  for (size_t i = 0; i < relay->config.profile_count; ++i) {
    struct readiness_probe *probe = &relay->probes[i];
    if (probe->source != i) {
      probe->ready_until = relay->probes[probe->source].ready_until;
      continue;
    }
    if (probe->connection) {
      if (now >= probe->deadline) {
        probe->ready_until = 0;
        probe->connection->is_closing = 1;
      }
    } else if (now >= probe->next_at && relay->config.profiles[i].backend_stats[0]) {
      probe->profile = &relay->config.profiles[i];
      probe->next_at = now + 2000;
      probe->deadline = now + 1500;
      probe->connection = mg_http_connect(&relay->mgr, probe->profile->backend_stats, probe_stats_event, probe);
      if (!probe->connection) probe->ready_until = 0;
    }
  }
}

#define RELAY_METRICS(X) \
  X(sessions_active, relay->session_count) \
  X(streams_active, relay->stream_count) \
  X(sessions_limit, relay->config.max_sessions) \
  X(buffered_bytes, relay->buffered) \
  X(sessions_created_total, relay->sessions_created) \
  X(sessions_closed_total, relay->sessions_closed) \
  X(streams_opened_total, relay->streams_opened) \
  X(streams_rejected_total, relay->streams_rejected) \
  X(bytes_up_total, relay->bytes_up) \
  X(bytes_down_total, relay->bytes_down) \
  X(bridge_issued_total, relay->bridge_issued) \
  X(bootstrap_full_total, relay->bootstrap_full) \
  X(session_full_total, relay->session_full) \
  X(headers_over_30_total, relay->headers_over_30) \
  X(ws_upgrades_total, relay->ws_upgrades) \
  X(ws_rejected_total, relay->ws_rejected) \
  X(ws_timeouts_total, relay->ws_timeouts) \
  X(ws_disconnected_total, relay->ws_disconnected) \
  X(peers_active, relay->peer_count) \
  X(peers_limit, relay->peer_limit) \
  X(peers_full_total, relay->peers_full) \
  X(streams_limit, (unsigned) STREAMS_GLOBAL_MAX) \
  X(ws_active, relay->ws_active) \
  X(ws_waiting_bytes, relay->ws_waiting) \
  X(ws_attach_timeouts_total, relay->ws_attach_timeouts) \
  X(ws_handshake_rejected_total, relay->ws_handshake_rejected) \
  X(ws_pauses_total, relay->ws_pauses) \
  X(ws_wait_timeouts_total, relay->ws_wait_timeouts) \
  X(ws_drain_timeouts_total, relay->ws_drain_timeouts) \
  X(backend_dial_failed_total, relay->backend_dial_failed) \
  X(accepted_total, relay->accepted) \
  X(http_requests_total, relay->http_requests) \
  X(parser_rejected_total, relay->parser_rejected) \
  X(header_limit_total, relay->header_limit) \
  X(body_limit_total, relay->body_limit) \
  X(http_incomplete_total, relay->http_incomplete) \
  X(http_timeouts_total, relay->http_timeouts) \
  X(bridge_attempts_total, relay->bridge_attempts) \
  X(bridge_shape_total, relay->bridge_shape) \
  X(bridge_mismatch_total, relay->bridge_mismatch) \
  X(host_rejected_total, relay->host_rejected) \
  X(token_invalid_total, relay->token_invalid) \
  X(token_inactive_total, relay->token_inactive) \
  X(hello_rejected_total, relay->hello_rejected) \
  X(cookie_rejected_total, relay->cookie_rejected) \
  X(backend_unready_total, relay->backend_unready) \
  X(js_missing_total, relay->js_missing) \
  X(js_timeout_total, relay->js_timeout) \
  X(js_error_total, relay->js_error) \
  X(ws_bad_headers_total, relay->ws_bad_headers) \
  X(ws_bad_session_total, relay->ws_bad_session) \
  X(ws_busy_total, relay->ws_busy) \
  X(ws_protocol_error_total, relay->ws_protocol_error) \
  X(ws_close_received_total, relay->ws_close_received) \
  X(session_expired_total, relay->session_expired)

#define METRIC_INDEX(name, value) METRIC_##name,
enum { RELAY_METRICS(METRIC_INDEX) METRIC_COUNT };
#undef METRIC_INDEX

static bool is_counter(size_t index) {
#define METRIC_NAME(name, value) #name,
  static const char *const names[] = { RELAY_METRICS(METRIC_NAME) };
#undef METRIC_NAME
  size_t length = strlen(names[index]);
  return length >= 6 && !strcmp(names[index] + length - 6, "_total");
}

// The supervisor reads snapshots without taking locks in the I/O workers.
// Each field is atomic because a report can be read while it is published.
_Static_assert(ATOMIC_LONG_LOCK_FREE == 2 && ATOMIC_LLONG_LOCK_FREE == 2,
               "Worker reporting requires lock-free 64-bit atomics");
struct worker_report {
  _Atomic uint64_t heartbeat, ready_until;
  _Atomic uint64_t values[METRIC_COUNT];
};

static uint64_t backend_deadline(const struct relay *relay) {
  uint64_t until = UINT64_MAX;
  for (size_t i = 0; i < relay->config.profile_count; ++i) {
    if (relay->probes[i].ready_until < until) until = relay->probes[i].ready_until;
  }
  return until;
}

static void publish(const struct relay *relay, uint64_t now) {
  struct worker_report *report = &relay->reports[relay->worker_id];
#define STORE_METRIC(name, value) atomic_store_explicit(&report->values[METRIC_##name], (value), memory_order_relaxed);
  RELAY_METRICS(STORE_METRIC)
#undef STORE_METRIC
  atomic_store_explicit(&report->ready_until, backend_deadline(relay), memory_order_release);
  atomic_store_explicit(&report->heartbeat, now, memory_order_release);
}

static size_t ready_workers(const struct relay *relay) {
  uint64_t now = mg_millis();
  if (!relay->reports) return backend_deadline(relay) > now;
  size_t ready = 0;
  for (size_t i = 0; i < relay->config.workers; ++i) {
    struct worker_report *report = &relay->reports[i];
    if (atomic_load_explicit(&report->heartbeat, memory_order_acquire) + 5000 > now &&
        atomic_load_explicit(&report->ready_until, memory_order_acquire) > now) ++ready;
  }
  return ready;
}

static void metrics_reply(struct mg_connection *connection, const struct relay *relay) {
  uint64_t values[METRIC_COUNT] = {0};
  if (relay->reports) {
    memcpy(values, relay->retired_metrics, sizeof(values));
    uint64_t now = mg_millis();
    for (size_t w = 0; w < relay->config.workers; ++w) {
      struct worker_report *report = &relay->reports[w];
      bool live = atomic_load_explicit(&report->heartbeat, memory_order_acquire) + 5000 > now;
      for (size_t i = 0; i < METRIC_COUNT; ++i) {
        if (live || is_counter(i)) values[i] += atomic_load_explicit(&report->values[i], memory_order_relaxed);
      }
    }
  } else {
#define LOCAL_METRIC(name, value) values[METRIC_##name] = (value);
    RELAY_METRICS(LOCAL_METRIC)
#undef LOCAL_METRIC
  }
  char text[8192];
  int length = snprintf(text, sizeof(text),
    "tproxy_process_id %d\ntproxy_process_start_seconds %jd\n"
    "tproxy_workers_configured %zu\ntproxy_workers_ready %zu\ntproxy_worker_restarts_total %" PRIu64 "\n"
#define METRIC_FORMAT(name, value) "tproxy_" #name " %" PRIu64 "\n"
    RELAY_METRICS(METRIC_FORMAT)
#undef METRIC_FORMAT
    , (int) getpid(), (intmax_t) process_started, relay->config.workers, ready_workers(relay), relay->worker_restarts
#define METRIC_VALUE(name, value) , values[METRIC_##name]
    RELAY_METRICS(METRIC_VALUE)
#undef METRIC_VALUE
  );
  if (length < 0 || (size_t) length >= sizeof(text)) retry_later(connection);
  else http_reply(connection, 200, "Content-Type: text/plain; version=0.0.4\r\n", text, (size_t) length);
}

static void admin_request(struct peer *peer, struct mg_http_message *request) {
  const struct relay *relay = peer->relay;
  if (!string_eq(request->method, "GET")) {
    not_found(peer->connection);
  } else if (string_eq(request->uri, "/healthz")) {
    http_reply(peer->connection, 200, "Content-Type: text/plain; charset=utf-8\r\n", "ok\n", 3);
  } else if (string_eq(request->uri, "/readyz")) {
    if (!ready_workers(relay)) {
      static const char message[] = "backend or upstream unavailable\n";
      http_reply(peer->connection, 503, "Content-Type: text/plain; charset=utf-8\r\n", message, sizeof(message) - 1);
      return;
    }
    http_reply(peer->connection, 200, "Content-Type: text/plain; charset=utf-8\r\n", "ok\n", 3);
  } else if (string_eq(request->uri, "/metrics")) {
    metrics_reply(peer->connection, relay);
  } else {
    not_found(peer->connection);
  }
}

static void event_for_listener(struct mg_connection *connection, int event, void *data, bool admin) {
  if (connection->is_listening) return;
  if (event == MG_EV_ACCEPT) {
    struct relay *relay = connection->fn_data;
    bool space = admin ? relay->admin_count < ADMIN_PEERS_MAX : relay->peer_count < relay->peer_limit;
    struct peer *peer = space ? calloc(1, sizeof(*peer)) : NULL;
    connection->fn_data = peer;
    if (peer == NULL) {
      if (!admin) ++relay->peers_full;
      connection->is_closing = 1;
      return;
    }
    peer->connection = connection;
    peer->relay = relay;
    peer->admin = admin;
    peer->until = mg_millis() + 10000;
    if (admin) ++relay->admin_count;
    else { ++relay->peer_count; ++relay->accepted; }
    return;
  }
  if (event == MG_EV_OPEN) return;
  struct peer *peer = connection->fn_data;
  if (peer == NULL) return;
  if (event == MG_EV_ERROR && !admin && !peer->rejected) {
    peer->rejected = true;
    if (peer->web_socket) ++peer->relay->ws_protocol_error;
    else if (!peer->completed) ++peer->relay->parser_rejected;
  } else if (event == MG_EV_HTTP_HDRS) {
    if (peer->headers_seen && !peer->completed) return;
    peer->completed = false;
    peer->headers_seen = true;
    struct mg_http_message *request = data;
    size_t max_body = MG_MAX_RECV_SIZE;
    if (!admin && request->body.len > 64) {
      const char *base = peer->relay->config.base;
      size_t n = strlen(base);
      if (request->uri.len >= n && !memcmp(request->uri.buf, base, n)) {
        struct mg_str route = mg_str_n(request->uri.buf + n, request->uri.len - n);
        if (string_eq(route, "api/v1/session") &&
            classify_token(&peer->relay->config, bearer(request), false) == BOOTSTRAP)
          max_body = 64;
      }
    }
    if (request->head.len > HEADER_MAX || request->head.len > MG_MAX_RECV_SIZE ||
        request->body.len > MG_MAX_RECV_SIZE - request->head.len || request->body.len > max_body) {
      if (!admin) {
        if (request->head.len > HEADER_MAX) ++peer->relay->header_limit;
        else ++peer->relay->body_limit;
      }
      peer->rejected = true;
      connection->is_closing = 1;
      return;
    }
  } else if (event == MG_EV_HTTP_MSG) {
    if (connection->is_closing || connection->is_draining || stopping) return;
    struct mg_http_message *request = data;
    peer->completed = true;
    if (!admin) ++peer->relay->http_requests;
    peer->until = mg_millis() + IDLE_MS;
    if (peer->admin) admin_request(peer, request);
    else public_request(peer, request);
  } else if (event == MG_EV_WS_MSG) {
    apply_ws(peer, data);
  } else if (event == MG_EV_WS_CTL && peer->session) {
    if ((((struct mg_ws_message *) data)->flags & 15) == WEBSOCKET_OP_CLOSE)
      ++peer->relay->ws_close_received;
    peer->last_ws = peer->session->activity = mg_millis();
  } else if (event == MG_EV_READ && peer->tunnel && peer->origin) {
    peer->until = mg_millis() + IDLE_MS;
    pipe_bytes(connection, peer->origin, false);
  } else if (event == MG_EV_READ && !peer->completed) {
    peer->received = true;
    if (!peer->headers_seen && !peer->rejected && connection->recv.len > HEADER_MAX) {
      if (!admin) ++peer->relay->header_limit;
      peer->rejected = true;
      connection->is_closing = 1;
    }
  } else if (event == MG_EV_WRITE && peer->origin) {
    peer->until = mg_millis() + IDLE_MS;
    read_origin(peer, false);
  } else if (event == MG_EV_POLL) {
    uint64_t now = mg_millis();
    // A one-off large frame must not pin its full capacity for an idle socket.
    if (peer->web_socket && connection->recv.len == 0 &&
        connection->recv.size > WS_SEND_HIGH && now >= peer->last_ws + 2000)
      mg_iobuf_free(&connection->recv);
    if (peer->web_socket && connection->is_draining) {
      if (!peer->drain_until) peer->drain_until = now + WS_DRAIN_MS;
      if (now >= peer->drain_until) {
        ++peer->relay->ws_drain_timeouts;
        connection->is_closing = 1;
      }
    } else if (peer->ws_wait.len && !connection->is_closing) retry_ws(peer, now);
    if (!peer->web_socket && !peer->flow && now >= peer->until) {
      if (!admin && !peer->completed) ++peer->relay->http_timeouts;
      connection->is_closing = 1;
    }
  } else if (event == MG_EV_CLOSE) {
    if (!admin && peer->received && !peer->completed && !peer->rejected)
      ++peer->relay->http_incomplete;
    if (peer->web_socket && peer->session) ++peer->relay->ws_disconnected;
    if (peer->origin) {
      peer->origin->fn_data = NULL;
      peer->origin->is_closing = 1;
    }
    release_ws_wait(peer);
    detach_peer(peer);
    if (peer->web_socket) --peer->relay->ws_active;
    if (peer->admin) --peer->relay->admin_count;
    else --peer->relay->peer_count;
    connection->fn_data = NULL;
    free(peer);
  }
}

void peer_event(struct mg_connection *connection, int event, void *data) {
  event_for_listener(connection, event, data, false);
}

static void admin_event(struct mg_connection *connection, int event, void *data) {
  event_for_listener(connection, event, data, true);
}

static void stop_relay(int signal_number) {
  (void) signal_number;
  stopping = 1;
}

static int run_worker(struct relay *relay, bool standalone) {
  relay->bootstrap_capacity = 4 * relay->config.max_sessions;
  if (relay->bootstrap_capacity < 4096) relay->bootstrap_capacity = 4096;
  relay->bootstraps = calloc(relay->bootstrap_capacity, sizeof(*relay->bootstraps));
  if (!relay->bootstraps) return EXIT_FAILURE;
  char endpoint[ADDRESS_LEN];
  const char *listen = relay->config.listen;
  if (relay->worker_id) {
    snprintf(endpoint, sizeof(endpoint), "http://127.0.0.1:%zu",
             relay->config.worker_port + relay->worker_id - 1);
    listen = endpoint;
  }
  if (relay->worker_id && relay->config.backend_port_start) {
    char backend[ADDRESS_LEN];
    snprintf(backend, sizeof(backend), "tcp://127.0.0.1:%zu", relay->config.backend_base);
    for (size_t i = 0; i < relay->config.profile_count; ++i) {
      struct profile *profile = &relay->config.profiles[i];
      if (!strcmp(profile->backend, backend))
        snprintf(profile->backend, sizeof(profile->backend), "tcp://127.0.0.1:%zu",
                 relay->config.backend_port_start + relay->worker_id - 1);
    }
  }
  // Stagger probe traffic across workers after a deployment or outage.
  uint64_t started_at = mg_millis();
  for (size_t i = 0; i < relay->config.profile_count; ++i) {
    struct readiness_probe *probe = &relay->probes[i];
    const struct profile *profile = &relay->config.profiles[i];
    probe->next_at = started_at + relay->worker_id * 25;
    for (; probe->source < i; ++probe->source) {
      const struct profile *other = &relay->config.profiles[probe->source];
      if (!strcmp(profile->backend, other->backend) && !strcmp(profile->backend_stats, other->backend_stats)) break;
    }
  }
  mg_mgr_init(&relay->mgr);
  relay->listener = mg_http_listen(&relay->mgr, listen, peer_event, relay);
  if (standalone) relay->admin = mg_http_listen(&relay->mgr, relay->config.admin_listen, admin_event, relay);
  bool started = relay->listener && (!standalone || relay->admin);
  if (started) {
    fprintf(stderr, "WEB worker %zu (PID %d) listening on %s with %zu profile(s).\n",
            relay->worker_id, (int) getpid(), listen, relay->config.profile_count);
    uint64_t next_report = 0;
    while (!stopping) {
      mg_mgr_poll(&relay->mgr, relay->session_count ? 25 : 100);
      on_tick(relay);
      poll_readiness(relay);
      uint64_t now = mg_millis();
      if (relay->reports && now >= next_report) {
        publish(relay, now);
        next_report = now + 250;
      }
    }
    // The next poll closes the listeners while queued WebSocket closes drain.
    relay->listener->is_closing = 1;
    if (relay->admin) relay->admin->is_closing = 1;
    for (struct session *session = relay->sessions; session; session = session->next) close_session(session);
    on_tick(relay);
    uint64_t deadline = mg_millis() + 500;
    while (relay->ws_active && mg_millis() < deadline) mg_mgr_poll(&relay->mgr, 10);
  } else {
    fprintf(stderr, "WEB worker %zu could not bind %s or its admin listener.\n", relay->worker_id, listen);
  }
  mg_mgr_free(&relay->mgr);
  free(relay->bootstraps);
  return started ? EXIT_SUCCESS : EXIT_FAILURE;
}

struct child {
  pid_t pid;
  uint64_t started, retry_at;
  unsigned delay;
};

static void reap_worker(struct relay *relay, struct child *child, size_t id, uint64_t now) {
  if (child->pid > 0) ++relay->worker_restarts;
  fprintf(stderr, "WEB worker %zu (PID %d) exited.\n", id, (int) child->pid);
  for (size_t i = 0; i < METRIC_COUNT; ++i) {
    uint64_t value = atomic_exchange(&relay->reports[id].values[i], 0);
    if (is_counter(i)) relay->retired_metrics[i] += value;
  }
  child->pid = 0;
  atomic_store(&relay->reports[id].heartbeat, 0);
  atomic_store(&relay->reports[id].ready_until, 0);
  if (now - child->started >= 60000) child->delay = 0;
  child->delay = child->delay ? child->delay * 2 : 1;
  if (child->delay > 32) child->delay = 32;
  child->retry_at = now + child->delay * 1000;
}

static int supervise(struct relay *relay) {
  size_t count = relay->config.workers;
  size_t size = count * sizeof(*relay->reports);
  relay->reports = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (relay->reports == MAP_FAILED) return EXIT_FAILURE;
  for (size_t i = 0; i < count; ++i) {
    atomic_init(&relay->reports[i].heartbeat, 0);
    atomic_init(&relay->reports[i].ready_until, 0);
    for (size_t m = 0; m < METRIC_COUNT; ++m) atomic_init(&relay->reports[i].values[m], 0);
  }

  uint64_t retired[METRIC_COUNT] = {0};
  relay->retired_metrics = retired;
  struct child children[MAX_RELAY_WORKERS] = {0};
  const pid_t supervisor = getpid();
  mg_mgr_init(&relay->mgr);
  relay->admin = mg_http_listen(&relay->mgr, relay->config.admin_listen, admin_event, relay);
  if (!relay->admin) {
    fprintf(stderr, "WEB relay could not bind its admin listener.\n");
    mg_mgr_free(&relay->mgr);
    munmap(relay->reports, size);
    return EXIT_FAILURE;
  }
  while (!stopping) {
    uint64_t now = mg_millis();
    for (size_t i = 0; i < count && !stopping; ++i) {
      struct child *child = &children[i];
      if (child->pid > 0) {
        pid_t exited = waitpid(child->pid, NULL, WNOHANG);
        if (exited > 0) reap_worker(relay, child, i, now);
        else if (!exited && now - child->started >= 15000 &&
                 atomic_load(&relay->reports[i].heartbeat) + 15000 <= now) {
          fprintf(stderr, "WEB worker %zu stopped reporting. Restarting it.\n", i);
          kill(child->pid, SIGKILL);
        }
      }
      if (child->pid > 0 || now < child->retry_at) continue;
      child->started = now;
      child->pid = fork();
      if (!child->pid) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != supervisor) _exit(EXIT_FAILURE);
        // Workers never serve or inherit the supervisor's admin connections.
        // Mongoose's epoll instance is shared across fork until its fd closes.
        for (struct mg_connection *c = relay->mgr.conns; c; c = c->next) close((int) (intptr_t) c->fd);
        close(relay->mgr.epoll_fd);
        relay->admin = NULL;
        relay->worker_id = i;
        _exit(run_worker(relay, false));
      }
      if (child->pid < 0) reap_worker(relay, child, i, now);
    }
    mg_mgr_poll(&relay->mgr, 250);
  }
  for (size_t i = 0; i < count; ++i) if (children[i].pid > 0) kill(children[i].pid, SIGTERM);
  uint64_t deadline = mg_millis() + 2000;
  size_t running;
  do {
    running = 0;
    for (size_t i = 0; i < count; ++i) {
      pid_t pid = children[i].pid;
      if (pid <= 0) continue;
      if (waitpid(pid, NULL, WNOHANG) == pid) children[i].pid = 0;
      else ++running;
    }
    if (running) usleep(20000);
  } while (running && mg_millis() < deadline);
  for (size_t i = 0; i < count; ++i) {
    pid_t pid = children[i].pid;
    if (pid <= 0) continue;
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
  }
  mg_mgr_free(&relay->mgr);
  munmap(relay->reports, size);
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  process_started = time(NULL);
  const char *file = "config.json", *profiles = NULL;
  bool check = false;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "-check") == 0) check = true;
    else if (strcmp(argv[i], "-config") == 0 && i + 1 < argc) file = argv[++i];
    else if (strcmp(argv[i], "-profiles-file") == 0 && i + 1 < argc) profiles = argv[++i];
    else {
      fprintf(stderr, "Usage: %s [-config FILE] [-profiles-file FILE] [-check]\n", argv[0]);
      return EXIT_FAILURE;
    }
  }
  struct relay *relay = calloc(1, sizeof(*relay));
  if (relay == NULL) return EXIT_FAILURE;
  if (!load_config(&relay->config, file, profiles)) {
    fprintf(stderr, "Invalid WEB relay configuration or unreadable site, profiles or token key.\n");
    EVP_CIPHER_CTX_free(relay->config.filter);
    free(relay);
    return EXIT_FAILURE;
  }
  int result = EXIT_SUCCESS;
  if (check) {
    puts("configuration is valid");
  } else {
    signal(SIGTERM, stop_relay);
    signal(SIGINT, stop_relay);
    signal(SIGPIPE, SIG_IGN);
    mg_log_set(MG_LL_NONE);
    relay->peer_limit = 3 * relay->config.max_sessions;
    if (relay->peer_limit < 3072) relay->peer_limit = 3072;
    result = relay->config.workers == 1 ? run_worker(relay, true) : supervise(relay);
  }
  EVP_CIPHER_CTX_free(relay->config.filter);
  OPENSSL_cleanse(relay->config.token_key, sizeof(relay->config.token_key));
  free(relay);
  return result;
}

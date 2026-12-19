#ifndef WEBPROXY_RELAY_H
#define WEBPROXY_RELAY_H

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <signal.h>
#include <openssl/evp.h>
#include "vendor/mongoose.h"
#include "secret.h"
#include "workers.h"

#if MG_MAX_HTTP_HEADERS < 16 || MG_MAX_HTTP_HEADERS > 256
#error "Choose HTTP_HEADERS between 16 and 256"
#endif
#define TOKEN_LEN 43
#define KEY_LEN 32
#define HOST_LEN 253
#define PREFIX_LEN 128
#define ADDRESS_LEN 80
#define PROFILE_MAX 32
#define DEFAULT_MAX_SESSIONS 128
#define STREAMS_MAX 128
#define STREAMS_GLOBAL_MAX 4096
#define CLOSED_STREAMS_MAX 4096
#define BOOTSTRAP_BUCKETS (8 * MAX_SESSION_LIMIT)
#define SESSION_BUCKETS (2 * MAX_SESSION_LIMIT)
#define ADMIN_PEERS_MAX 32
#define WS_SEND_HIGH (256 * 1024)
#define WS_DRAIN_MS 5000
#define WS_ATTACH_MS 30000
#define STREAM_RECORDS_MAX (STREAMS_GLOBAL_MAX * 2)
#ifndef HEADER_MAX
#define HEADER_MAX (16 * 1024)
#endif
#define BATCH_MAX (2 * 1024 * 1024)
#define FRAME_MAX (1024 * 1024)
#define FRAME_COUNT_MAX 4096
#define CHUNK_MAX (64 * 1024)
#define STREAM_WINDOW (4 * 1024 * 1024)
#define SESSION_BYTES_MAX (32 * 1024 * 1024)
#define RELAY_BYTES_MAX (512 * 1024 * 1024)
#define POLL_MS 25000
#define DIAL_MS 5000
#define IDLE_MS 75000
#define RECONNECT_MS 120000
#define BOOTSTRAP_MS 120000

enum carrier { HTTPS, HTTPS_LANES, WEBSOCKET, WEBSOCKET_LANES };
enum frame_type { OPEN = 1, DATA, CLOSE, WINDOW, PING, PONG, HELLO = 16, WELCOME, BYE = 31 };
enum token_kind { EXTERNAL, BOOTSTRAP, SESSION };

struct profile {
  enum carrier carrier;
  char backend[ADDRESS_LEN];
  char backend_stats[ADDRESS_LEN];
  char capability[TOKEN_LEN + 1];
};

struct config {
  char hostname[HOST_LEN + 1];
  char base[PREFIX_LEN + 3];
  char listen[ADDRESS_LEN];
  char admin_listen[ADDRESS_LEN];
  char public_dir[PATH_MAX];
  char public_upstream[ADDRESS_LEN];
  bool legacy_static;
  unsigned char token_key[KEY_LEN];
  EVP_CIPHER_CTX *filter;
  struct profile profiles[PROFILE_MAX];
  size_t profile_count, max_sessions;
  size_t workers, worker_port, backend_base, backend_port_start;
};

struct bootstrap {
  struct bootstrap *hash_next;
  char token[TOKEN_LEN + 1];
  struct profile *profile;
  struct session *session;
  uint64_t until;
  bool consumed, reported;
};

struct readiness_probe {
  struct mg_connection *connection;
  const struct profile *profile;
  uint64_t next_at, deadline, ready_until;
  size_t source;
};

struct worker_report;

struct relay {
  struct mg_mgr mgr;
  struct config config;
  struct bootstrap *bootstraps;
  struct bootstrap *bootstrap_index[BOOTSTRAP_BUCKETS];
  struct session *session_index[SESSION_BUCKETS];
  size_t bootstrap_cursor, bootstrap_capacity, peer_limit, worker_id;
  uint64_t bootstrap_retry;
  struct worker_report *reports;
  uint64_t *retired_metrics, worker_restarts;
  struct readiness_probe probes[PROFILE_MAX];
  struct session *sessions;
  struct mg_connection *listener;
  struct mg_connection *admin;
  size_t session_count, stream_count, stream_records, peer_count, admin_count, buffered, ws_waiting;
  uint64_t peers_full, ws_attach_timeouts, ws_pauses, ws_wait_timeouts, ws_drain_timeouts;
  uint64_t ws_handshake_rejected, backend_dial_failed;
  size_t ws_active;
  uint64_t sessions_created, sessions_closed, streams_opened, streams_rejected;
  uint64_t bridge_issued, bootstrap_full, session_full, headers_over_30;
  uint64_t ws_upgrades, ws_rejected, ws_timeouts, ws_disconnected;
  uint64_t accepted, http_requests, parser_rejected, header_limit;
  uint64_t body_limit, http_incomplete, http_timeouts, bridge_attempts;
  uint64_t bridge_shape, bridge_mismatch, host_rejected, token_invalid;
  uint64_t token_inactive, hello_rejected, cookie_rejected, backend_unready;
  uint64_t js_missing, js_timeout, js_error, ws_bad_headers;
  uint64_t ws_bad_session, ws_busy, ws_protocol_error, ws_close_received;
  uint64_t session_expired;
  uint64_t bytes_up, bytes_down, tock;
};

struct flow {
  struct mg_iobuf pending, replay;
  struct peer *poll, *socket;
  uint64_t up_seq, cursor, poll_until;
  unsigned char last_up[32];
};

struct session {
  struct relay *relay;
  struct session *next, *hash_next;
  struct profile *profile;
  struct bootstrap *bootstrap;
  size_t ws_waiting;
  struct stream *streams;
  struct flow main;
  char token[TOKEN_LEN + 1];
  uint64_t activity;
  size_t buffered, live_count, stream_records;
  uint32_t *closed_ids;
  size_t closed_head, closed_count, closed_capacity;
  bool closing;
};

struct stream {
  struct session *session;
  struct stream *next;
  struct flow flow;
  struct mg_connection *backend;
  uint64_t dial_until, closed_until;
  uint32_t id, rx_credit, tx_credit, pending_credit;
  bool opened, dialed, closed;
};

struct peer {
  struct relay *relay;
  struct mg_connection *connection;
  struct mg_connection *origin;
  struct session *session;
  struct stream *stream;
  struct flow *flow;
  struct mg_iobuf ws_wait;
  uint64_t until, ping_at, last_ws, ws_wait_until, ws_retry_at, drain_until;
  bool received, headers_seen, completed, rejected;
  bool admin, web_socket, upgrading, tunnel, origin_replied;
};

const char *carrier_name(enum carrier carrier);
bool uses_lanes(enum carrier carrier);
bool uses_websocket(enum carrier carrier);
bool load_config(struct config *config, const char *path, const char *profiles_override);
bool configure_auth(struct config *config);
void bridge_capability(const struct config *config, const unsigned char *secret,
                       size_t size, char out[TOKEN_LEN + 1]);
bool make_token(const struct config *config, enum token_kind kind, char out[TOKEN_LEN + 1]);
enum token_kind classify_token(const struct config *config, struct mg_str token, bool tagged_only);
bool sensitive_metadata(const struct config *config, struct mg_http_message *request);

struct bootstrap *issue_bootstrap(struct relay *relay, struct profile *profile);
struct bootstrap *find_bootstrap(struct relay *relay, struct mg_str token);
struct session *find_session(struct relay *relay, struct mg_str token);
struct session *create_session(struct relay *relay, struct bootstrap *bootstrap);
void close_session(struct session *session);
bool closed_id(const struct session *session, uint32_t id);
struct stream *find_stream(struct session *session, uint32_t id);
struct stream *new_stream(struct session *session, uint32_t id);
void close_stream(struct stream *stream, bool notify);
void on_tick(struct relay *relay);
void detach_peer(struct peer *peer);
void park_poll(struct peer *peer, struct session *session, struct flow *flow, struct stream *stream);
void send_down(struct peer *peer, struct session *session, struct flow *flow,
               struct stream *stream, uint64_t cursor);
enum batch_result { BATCH_OK, BATCH_BAD, BATCH_BLOCKED };
enum batch_result apply_batch(struct session *session, struct mg_str body,
                              bool lane_bound, uint32_t lane, bool require_open);
uint32_t read_u32(const unsigned char *bytes);
void digest(struct mg_str data, unsigned char output[32]);

void http_reply(struct mg_connection *connection, int status, const char *extra,
                const void *body, size_t size);
void not_found(struct mg_connection *connection);
void retry_later(struct mg_connection *connection);
void release_ws_wait(struct peer *peer);
void peer_event(struct mg_connection *connection, int event, void *data);

#endif

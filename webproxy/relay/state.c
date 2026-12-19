#include "relay.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static void backend_event(struct mg_connection *connection, int event, void *data);

uint32_t read_u32(const unsigned char *p) {
  return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static void write_u32(unsigned char *p, uint32_t value) {
  p[0] = (unsigned char) (value >> 24);
  p[1] = (unsigned char) (value >> 16);
  p[2] = (unsigned char) (value >> 8);
  p[3] = (unsigned char) value;
}

static bool room(struct session *session, size_t amount, bool data) {
  size_t reserve = data ? BATCH_MAX + 65536 : 0;
  return amount + reserve <= SESSION_BYTES_MAX - session->buffered &&
         amount + reserve <= RELAY_BYTES_MAX - session->relay->buffered;
}

static void charge(struct session *session, size_t count) {
  session->buffered += count;
  session->relay->buffered += count;
}

static void release(struct session *session, size_t count) {
  session->buffered -= count;
  session->relay->buffered -= count;
}

static bool queue_frame(struct stream *stream, enum frame_type type, const void *data, size_t size) {
  struct session *session = stream->session;
  struct flow *flow = uses_lanes(session->profile->carrier) ? &stream->flow : &session->main;
  struct mg_iobuf *pending = &flow->pending;
  const size_t count = 8 + size, position = pending->len;
  if (!room(session, count, type == DATA)) return false;
  unsigned char header[8] = {
    (unsigned char) type, (unsigned char) (stream->id >> 16),
    (unsigned char) (stream->id >> 8), (unsigned char) stream->id, 0, 0, 0, 0
  };
  write_u32(header + 4, (uint32_t) size);
  // Grow in steps. Appending a control frame must not copy a large backlog.
  if (position + count > pending->size) {
    size_t capacity = position + count;
    if (pending->size && capacity < pending->size * 2) capacity = pending->size * 2;
    if (capacity > SESSION_BYTES_MAX) capacity = SESSION_BYTES_MAX;
    if (!mg_iobuf_resize(pending, capacity)) return false;
  }
  memcpy(pending->buf + position, header, sizeof(header));
  if (size) memcpy(pending->buf + position + sizeof(header), data, size);
  pending->len = position + count;
  charge(session, count);
  return true;
}

static void drop_pending_data(struct session *session, struct flow *flow, uint32_t id) {
  struct mg_iobuf *buffer = &flow->pending;
  size_t write = 0;
  for (size_t read = 0; read < buffer->len;) {
    unsigned char *frame = buffer->buf + read;
    size_t size = 8 + read_u32(frame + 4);
    uint32_t stream = read_u32(frame) & 0x00ffffff;
    if (stream == id && (frame[0] == DATA || frame[0] == WINDOW)) {
      release(session, size);
    } else {
      memmove(buffer->buf + write, frame, size);
      write += size;
    }
    read += size;
  }
  if (write == 0) mg_iobuf_free(buffer);
  else buffer->len = write;
}

static bool token_equal(const char written[TOKEN_LEN + 1], struct mg_str supplied) {
  return supplied.len == TOKEN_LEN && memcmp(written, supplied.buf, TOKEN_LEN) == 0;
}

struct bootstrap *issue_bootstrap(struct relay *relay, struct profile *profile) {
  uint64_t now = mg_millis();
  for (size_t i = 0; i < BOOTSTRAPS_MAX; ++i) {
    struct bootstrap *item = &relay->bootstraps[i];
    if (item->until > now) continue;
    if (!make_token(&relay->config, BOOTSTRAP, item->token)) return NULL;
    item->profile = profile;
    item->session = NULL;
    item->consumed = false;
    item->until = now + BOOTSTRAP_MS;
    ++relay->bridge_issued;
    return item;
  }
  ++relay->bootstrap_full;
  return NULL;
}

struct bootstrap *find_bootstrap(struct relay *relay, struct mg_str token) {
  uint64_t now = mg_millis();
  for (size_t i = 0; i < BOOTSTRAPS_MAX; ++i) {
    struct bootstrap *item = &relay->bootstraps[i];
    if (item->until > now && token_equal(item->token, token)) return item;
  }
  return NULL;
}

struct session *find_session(struct relay *relay, struct mg_str token) {
  for (struct session *item = relay->sessions; item; item = item->next) {
    if (!item->closing && token_equal(item->token, token)) return item;
  }
  return NULL;
}

struct session *create_session(struct relay *relay, struct bootstrap *bootstrap) {
  if (bootstrap->consumed) return bootstrap->session;
  if (relay->session_count >= relay->config.max_sessions) {
    ++relay->session_full;
    return NULL;
  }
  struct session *session = calloc(1, sizeof(*session));
  if (session == NULL) return NULL;
  if (!make_token(&relay->config, SESSION, session->token)) {
    free(session);
    return NULL;
  }
  session->relay = relay;
  session->profile = bootstrap->profile;
  session->activity = mg_millis();
  session->next = relay->sessions;
  relay->sessions = session;
  ++relay->session_count;
  ++relay->sessions_created;
  bootstrap->consumed = true;
  bootstrap->session = session;
  session->bootstrap = bootstrap;
  return session;
}

static bool closed_id(const struct session *session, uint32_t id) {
  for (size_t i = 0; i < session->closed_count; ++i) {
    if (session->closed_ids[i] == id) return true;
  }
  return false;
}

struct stream *find_stream(struct session *session, uint32_t id) {
  for (struct stream *stream = session->streams; stream; stream = stream->next) {
    if (stream->id == id) return stream;
  }
  return NULL;
}

struct stream *new_stream(struct session *session, uint32_t id) {
  if (session->stream_records >= CLOSED_STREAMS_MAX ||
      session->relay->stream_records >= STREAM_RECORDS_MAX) return NULL;
  struct stream *stream = calloc(1, sizeof(*stream));
  if (stream == NULL) return NULL;
  stream->session = session;
  stream->id = id;
  stream->rx_credit = stream->tx_credit = STREAM_WINDOW;
  stream->dial_until = mg_millis() + DIAL_MS;
  stream->next = session->streams;
  session->streams = stream;
  ++session->stream_records;
  ++session->relay->stream_records;
  return stream;
}

static void unlink_backend(struct stream *stream) {
  if (stream->backend == NULL) return;
  release(stream->session, stream->backend->send.len);
  stream->backend->fn_data = NULL;
  stream->backend->is_closing = 1;
  stream->backend = NULL;
}

void close_stream(struct stream *stream, bool notify) {
  if (stream->closed) return;
  struct session *session = stream->session;
  stream->closed = true;
  stream->closed_until = mg_millis() + RECONNECT_MS;
  if (stream->opened) {
    session->closed_ids[session->closed_head] = stream->id;
    session->closed_head = (session->closed_head + 1) % CLOSED_STREAMS_MAX;
    if (session->closed_count < CLOSED_STREAMS_MAX) ++session->closed_count;
    --session->live_count;
    --session->relay->stream_count;
  }
  unlink_backend(stream);
  struct flow *flow = uses_lanes(session->profile->carrier) ? &stream->flow : &session->main;
  drop_pending_data(session, flow, stream->id);
  if (notify && !session->closing && !queue_frame(stream, CLOSE, NULL, 0)) close_session(session);
}

static void open_stream(struct stream *stream) {
  struct session *session = stream->session;
  if (session->live_count >= STREAMS_MAX || session->relay->stream_count >= STREAMS_GLOBAL_MAX) {
    ++session->relay->streams_rejected;
    close_stream(stream, true);
    return;
  }
  stream->opened = true;
  ++session->live_count;
  ++session->relay->stream_count;
  ++session->relay->streams_opened;
  stream->dial_until = mg_millis() + DIAL_MS;
  stream->backend = mg_connect(&session->relay->mgr, session->profile->backend, backend_event, stream);
  if (stream->backend == NULL) {
    ++session->relay->backend_dial_failed;
    close_stream(stream, true);
  }
}

static void finish_poll(struct flow *flow, uint64_t cursor) {
  struct peer *peer = flow->poll;
  if (peer == NULL) return;
  char header[72];
  flow->poll = NULL;
  peer->flow = NULL;
  peer->session = NULL;
  peer->stream = NULL;
  snprintf(header, sizeof(header), "X-Down-Cursor: %" PRIu64 "\r\n", cursor);
  http_reply(peer->connection, 204, header, NULL, 0);
}

static void ws_finish(struct flow *flow) {
  struct peer *peer = flow->socket;
  if (peer == NULL) return;
  flow->socket = NULL;
  release_ws_wait(peer);
  peer->flow = NULL;
  peer->session = NULL;
  peer->stream = NULL;
  mg_ws_send(peer->connection, "", 0, WEBSOCKET_OP_CLOSE);
  peer->connection->is_draining = 1;
}

static void free_flow(struct session *session, struct flow *flow) {
  if (flow->poll) {
    struct peer *peer = flow->poll;
    flow->poll = NULL;
    peer->session = NULL;
    peer->stream = NULL;
    peer->flow = NULL;
    not_found(peer->connection);
  }
  ws_finish(flow);
  release(session, flow->pending.len + flow->replay.len);
  mg_iobuf_free(&flow->pending);
  mg_iobuf_free(&flow->replay);
}

void close_session(struct session *session) {
  if (session->closing) return;
  session->closing = true;
  --session->relay->session_count;
  ++session->relay->sessions_closed;
  // An expired slot can already have been assigned to a different session.
  struct bootstrap *item = session->bootstrap;
  if (item && item->session == session) {
    item->session = NULL;
    item->until = 0;
  }
  free_flow(session, &session->main);
  for (struct stream *stream = session->streams; stream; stream = stream->next) {
    close_stream(stream, false);
    free_flow(session, &stream->flow);
  }
}

void detach_peer(struct peer *peer) {
  struct stream *stream = peer->stream;
  struct session *session = peer->session;
  release_ws_wait(peer);
  if (peer->flow) {
    if (peer->flow->poll == peer) peer->flow->poll = NULL;
    if (peer->flow->socket == peer) peer->flow->socket = NULL;
  }
  peer->flow = NULL;
  peer->stream = NULL;
  peer->session = NULL;
  if (peer->web_socket) {
    if (stream) close_stream(stream, false);
    else if (session) close_session(session);
  }
}

void park_poll(struct peer *peer, struct session *session, struct flow *flow, struct stream *stream) {
  finish_poll(flow, flow->cursor);
  flow->poll = peer;
  flow->poll_until = mg_millis() + POLL_MS;
  peer->flow = flow;
  peer->session = session;
  peer->stream = stream;
  peer->connection->pfn_data = peer;
}

static size_t batch_length(const struct mg_iobuf *buffer) {
  size_t size = 0;
  for (size_t i = 0; i < FRAME_COUNT_MAX && size < buffer->len; ++i) {
    size_t frame = 8 + read_u32(buffer->buf + size + 4);
    if (size + frame > BATCH_MAX) break;
    size += frame;
  }
  return size;
}

void send_down(struct peer *peer, struct session *session, struct flow *flow,
               struct stream *stream, uint64_t cursor) {
  char header[112];
  bool replay = flow->replay.len && flow->cursor > 0 && cursor == flow->cursor - 1;
  if (!replay && cursor != flow->cursor) {
    not_found(peer->connection);
    return;
  }
  finish_poll(flow, flow->cursor);
  if (!replay) {
    release(session, flow->replay.len);
    mg_iobuf_free(&flow->replay);
    if (flow->pending.len) {
      size_t size = batch_length(&flow->pending);
      if (size == flow->pending.len) {
        flow->replay = flow->pending;
        memset(&flow->pending, 0, sizeof(flow->pending));
      } else {
        if (mg_iobuf_add(&flow->replay, 0, flow->pending.buf, size) != size) {
          retry_later(peer->connection);
          return;
        }
        mg_iobuf_del(&flow->pending, 0, size);
      }
      ++flow->cursor;
    }
  }
  if (flow->replay.len) {
    snprintf(header, sizeof(header), "Content-Type: application/octet-stream\r\nX-Down-Cursor: %" PRIu64 "\r\n",
             flow->cursor);
    http_reply(peer->connection, 200, header, flow->replay.buf, flow->replay.len);
  } else if (stream && stream->closed) {
    snprintf(header, sizeof(header), "X-Down-Cursor: %" PRIu64 "\r\nX-Lane-Closed: 1\r\n", flow->cursor);
    http_reply(peer->connection, 204, header, NULL, 0);
  } else {
    park_poll(peer, session, flow, stream);
  }
}

static void drain_backend(struct stream *stream) {
  struct mg_connection *backend = stream->backend;
  if (backend == NULL || !stream->dialed) return;
  if (stream->pending_credit) {
    unsigned char bytes[4];
    write_u32(bytes, stream->pending_credit);
    if (queue_frame(stream, WINDOW, bytes, sizeof(bytes))) {
      stream->rx_credit += stream->pending_credit;
      stream->pending_credit = 0;
    }
  }
  struct mg_iobuf *input = &backend->recv;
  struct flow *flow = uses_lanes(stream->session->profile->carrier) ?
      &stream->flow : &stream->session->main;
  struct mg_connection *socket = flow->socket ? flow->socket->connection : NULL;
  // Bound the bytes that a slow WebSocket can collect across all its streams.
  // Leave the remaining DATA at the backend until the socket drains.
  while (input->len && stream->tx_credit) {
    if (socket && flow->pending.len + socket->send.len >= WS_SEND_HIGH) break;
    size_t size = input->len < CHUNK_MAX ? input->len : CHUNK_MAX;
    if (size > stream->tx_credit) size = stream->tx_credit;
    if (!queue_frame(stream, DATA, input->buf, size)) break;
    stream->session->relay->bytes_down += size;
    stream->tx_credit -= (uint32_t) size;
    mg_iobuf_del(input, 0, size);
  }
  backend->is_full = input->len > 0 || !stream->tx_credit ||
      (socket && flow->pending.len + socket->send.len >= WS_SEND_HIGH);
}

static void backend_event(struct mg_connection *connection, int event, void *data) {
  struct stream *stream = connection->fn_data;
  if (stream == NULL) return;
  if (event == MG_EV_CONNECT) {
    stream->dialed = true;
  } else if (event == MG_EV_READ) {
    drain_backend(stream);
  } else if (event == MG_EV_WRITE) {
    long written = *(long *) data;
    if (written > 0) {
      release(stream->session, (size_t) written);
      stream->session->relay->bytes_up += (size_t) written;
      stream->pending_credit += (uint32_t) written;
    }
  } else if (event == MG_EV_CLOSE) {
    if (!stream->dialed) ++stream->session->relay->backend_dial_failed;
    release(stream->session, connection->send.len);
    stream->backend = NULL;
    close_stream(stream, true);
  }
}

struct frame {
  enum frame_type type;
  uint32_t id, size;
  const unsigned char *payload;
};

static bool parse_frame(struct mg_str body, size_t *cursor, struct frame *frame) {
  size_t offset = *cursor;
  if (body.len - offset < 8) return false;
  const unsigned char *bytes = (const unsigned char *) body.buf + offset;
  frame->type = (enum frame_type) bytes[0];
  frame->id = read_u32(bytes) & 0x00ffffff;
  frame->size = read_u32(bytes + 4);
  frame->payload = bytes + 8;
  if (frame->size > FRAME_MAX || frame->size > body.len - offset - 8) return false;
  *cursor += 8 + frame->size;
  if ((frame->type == OPEN || frame->type == CLOSE) && frame->id && !frame->size) return true;
  if (frame->type == DATA && frame->id && frame->size) return true;
  if (frame->type == WINDOW && frame->id && frame->size == 4 && read_u32(frame->payload) != 0) return true;
  return frame->type == PONG && !frame->id && frame->size <= CHUNK_MAX;
}

struct credit_change {
  uint32_t id, rx, tx;
  bool opened, ended;
};

enum batch_result apply_batch(struct session *session, struct mg_str body,
                              bool lane_bound, uint32_t lane, bool require_open) {
  if (!body.len || body.len > BATCH_MAX) return BATCH_BAD;
  bool late = lane_bound && lane && !require_open && find_stream(session, lane) == NULL;
  struct credit_change changes[FRAME_COUNT_MAX];
  size_t used = 0, bytes = 0, cursor = 0, count = 0;
  struct frame frame;
  // Validate the entire batch before connecting to MTProxy or changing credits.
  while (cursor < body.len && ++count <= FRAME_COUNT_MAX) {
    if (!parse_frame(body, &cursor, &frame) || (lane_bound && frame.id != lane) ||
        (count == 1 && require_open && frame.type != OPEN) || (late && frame.type == OPEN)) return BATCH_BAD;
    if (frame.type == PONG) continue;
    size_t i = 0;
    while (i < used && changes[i].id != frame.id) ++i;
    if (i == used) {
      struct stream *stream = find_stream(session, frame.id);
      changes[used++] = (struct credit_change) {
        .id = frame.id, .rx = stream ? stream->rx_credit : STREAM_WINDOW,
        .tx = stream ? stream->tx_credit : STREAM_WINDOW,
        .opened = stream && stream->opened,
        .ended = (stream && stream->closed) || closed_id(session, frame.id)
      };
    }
    struct credit_change *change = &changes[i];
    if (frame.type == OPEN) {
      if (change->opened || change->ended) return BATCH_BAD;
      change->opened = true;
    } else if (change->opened && !change->ended) {
      if (frame.type == CLOSE) {
        change->ended = true;
      } else if (frame.type == DATA) {
        if (frame.size > change->rx) return BATCH_BAD;
        change->rx -= frame.size;
        bytes += frame.size;
      } else {
        uint32_t credit = read_u32(frame.payload);
        if (credit > STREAM_WINDOW - change->tx) return BATCH_BAD;
        change->tx += credit;
      }
    }
  }
  if (cursor != body.len) return BATCH_BAD;
  if (bytes && !room(session, bytes, false)) return BATCH_BLOCKED;
  cursor = 0;
  while (cursor < body.len && parse_frame(body, &cursor, &frame) && !session->closing) {
    if (frame.type == PONG) continue;
    struct stream *stream = find_stream(session, frame.id);
    if (frame.type == OPEN) {
      if (stream == NULL) stream = new_stream(session, frame.id);
      if (stream) {
        open_stream(stream);
      } else {
        struct stream rejected = {.session = session, .id = frame.id};
        ++session->relay->streams_rejected;
        if (!uses_lanes(session->profile->carrier) && !queue_frame(&rejected, CLOSE, NULL, 0))
          close_session(session);
      }
    } else if (stream && stream->opened && !stream->closed) {
      if (frame.type == CLOSE) {
        close_stream(stream, false);
      } else if (frame.type == WINDOW) {
        stream->tx_credit += read_u32(frame.payload);
      } else if (stream->backend && mg_send(stream->backend, frame.payload, frame.size)) {
        stream->rx_credit -= frame.size;
        charge(session, frame.size);
      } else {
        close_stream(stream, true);
      }
    }
  }
  return BATCH_OK;
}

static void flush_flow(struct session *session, struct flow *flow, struct stream *stream, uint64_t now) {
  if (flow->poll) {
    if (flow->pending.len || (stream && stream->closed)) {
      struct peer *peer = flow->poll;
      flow->poll = NULL;
      peer->flow = NULL;
      peer->session = NULL;
      peer->stream = NULL;
      send_down(peer, session, flow, stream, flow->cursor);
    } else if (flow->poll_until <= now) {
      finish_poll(flow, flow->cursor);
    }
  }
  struct peer *peer = flow->socket;
  if (peer == NULL) return;
  struct mg_connection *socket = peer->connection;
  if (socket->is_closing || socket->is_draining) return;
  if (peer->last_ws + 2 * POLL_MS <= now) {
    ++session->relay->ws_timeouts;
    detach_peer(peer);
    socket->is_closing = 1;
    return;
  }
  if (peer->ping_at <= now) {
    mg_ws_send(socket, "", 0, WEBSOCKET_OP_PING);
    peer->ping_at = now + POLL_MS;
  }
  // Bytes handed to the socket are capped separately from queued carrier frames.
  if (flow->pending.len && socket->send.len < WS_SEND_HIGH) {
    size_t size = batch_length(&flow->pending);
    // Mongoose can return just the header length on payload allocation failure.
    // Every queued batch has at least one complete eight-byte stream header.
    if (mg_ws_send(socket, flow->pending.buf, size, WEBSOCKET_OP_BINARY) <= size) {
      socket->is_closing = 1;
      return;
    }
    mg_iobuf_del(&flow->pending, 0, size);
    if (!flow->pending.len && flow->pending.size > CHUNK_MAX) mg_iobuf_free(&flow->pending);
    release(session, size);
  }
  if (stream && stream->closed && !flow->pending.len) ws_finish(flow);
}

void on_tick(struct relay *relay) {
  uint64_t now = mg_millis();
  struct session **link = &relay->sessions;
  while (*link) {
    struct session *session = *link;
    if (!session->closing && session->activity + RECONNECT_MS <= now) close_session(session);
    // A failed upgrade may never be followed by the browser's DELETE.
    if (!session->closing && session->profile->carrier == WEBSOCKET &&
        !session->main.socket && session->activity + WS_ATTACH_MS <= now) {
      ++relay->ws_attach_timeouts;
      close_session(session);
    }
    struct stream **next = &session->streams;
    while (*next) {
      struct stream *stream = *next;
      if (!session->closing && !stream->closed) {
        if (!stream->dialed && stream->dial_until <= now) {
          ++relay->backend_dial_failed;
          close_stream(stream, true);
        } else drain_backend(stream);
      }
      if (!session->closing) flush_flow(session, &stream->flow, stream, now);
      if (session->closing || (stream->closed && (!uses_lanes(session->profile->carrier) || stream->closed_until <= now))) {
        free_flow(session, &stream->flow);
        *next = stream->next;
        --session->stream_records;
        --relay->stream_records;
        free(stream);
      } else {
        next = &stream->next;
      }
    }
    if (!session->closing) flush_flow(session, &session->main, NULL, now);
    if (session->closing) {
      *link = session->next;
      free(session);
    } else {
      link = &session->next;
    }
  }
}

# Telegram WEB relay in C

The relay implements the [Telegram WEB v1 wire protocol](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/PROTOCOL.md) with HTTP polling, independent HTTP lanes, WebSockets and independent WebSocket lanes. Caddy terminates public TLS. The C program binds to loopback and opens a separate loopback connection to MTProxy for each logical stream. The bridge script is embedded in the binary during the build.

The default launcher generates the JSON configuration and loads the relay via systemd. The binary also accepts `-config FILE`, `-profiles-file FILE` and `-check` for configuration management. Upgrades can reuse the existing profiles, client secret, token key, Caddyfile and listeners. Active sessions reconnect when the relay restarts.

Install the [build dependencies](../README.md#upgrade) and build from the checkout root.

```bash
bash webproxy/build.sh
```

The loopback listener uses bounded buffers and finite limits. A custom public HTTP origin can stream responses. Requests handled by the relay fit within its 3 MiB receive buffer. See the [readiness checks](../README.md#links-and-readiness) for a running deployment.

The local changes synchronize Linux epoll interest with read pauses, preserve WebSocket message boundaries on resume and suppress request dumps when logging is disabled. The networking library in `vendor` is [Cesanta Mongoose v7.24](https://github.com/cesanta/mongoose/tree/91b87a6bd8568f101680d4fc0db3d8773f74eb6c), distributed under its GPLv2 terms. See [LICENSE](vendor/LICENSE) and [COPYING](vendor/COPYING).

## Diagnosing repeated connection attempts

The optional read-only check samples the local administration port, by default 18181.
Run it once per device while the app stays in the foreground. Start the connection
after the sampling prompt. Use a quiet test window because counters cover every
client. Running as root includes aggregate journal matches when available.

```bash
sudo bash webproxy/webproxy-check.sh 30
```

The check prints no request values, user addresses, URLs or credentials. Journal
matches are approximate. The Caddy journal can cover other sites or omit requests. Only matching 400, 403, 429, 502, 503 and 504 entries are counted. An empty journal count cannot prove that the request succeeded.

| Counter change | Meaning |
| --- | --- |
| accepted | Public listener sockets admitted. Caddy may reuse one for many requests. |
| http_requests | Complete HTTP messages dispatched on that listener, including public pages. |
| parser_rejected | Mongoose errors before a completed HTTP request, including transport errors. |
| header_limit | Request head exceeds the 16 KiB byte budget. Excess header count can instead fail in the parser. |
| body_limit | Body exceeds the receive budget or authenticated bootstrap body exceeds 64 bytes. |
| http_incomplete | Connection closed with an incomplete request after receiving bytes. |
| http_timeouts | Pre-completion HTTP timeouts. May overlap incomplete requests. |
| bridge_attempts | Parsed queries containing literal `bridge=`, including unrelated matches. |
| bridge_shape | Such a query failed method, path or exact query shape checks. |
| bridge_mismatch | Correct shape but no enabled profile matched the supplied value. |
| host_rejected | A recognized credential or bridge lacked a single matching Host. |
| token_invalid | Credential-like API requests with no recognized token. This can include public traffic. |
| token_inactive | Recognized token without applicable live state. Expiry, cleanup and reuse can look alike. |
| hello_rejected | Session request with unacceptable method, token kind, media type or HELLO bytes. |
| cookie_rejected | Recognized HTTP API request excluded by Cookie. |
| backend_unready | New session deferred while the configured backend readiness check failed. |
| js_missing | Native fragment present but injected interface unavailable. |
| js_timeout | No opening handshake four seconds after port attachment. |
| js_error | Bridge reported a script error before a session was established. |
| ws_bad_headers | WebSocket request failed handshake header checks. |
| ws_bad_session | Missing session, wrong carrier or incompatible lane selection. |
| ws_busy | Socket already attached or lane identifier unavailable. |
| ws_protocol_error | Mongoose error on a WebSocket, including transport failures. |
| ws_close_received | Close control frame received while attached. |
| session_expired | Session reached its 120-second inactivity limit. |
| sessions_closed | Sessions marked closed, including timeouts and explicit closure. |
| streams_rejected | Stream record allocation or admission refused. |
| bridge_issued | A request matched a profile and the relay allocated a bootstrap token. |
| headers_over_30 | A recognized relay request had more than 30 headers. |
| bootstrap_full | All bootstrap slots on a worker were occupied. Each worker has at least 4,096 slots or four per allowed session, whichever is greater. Unused tokens expire after two minutes. |
| session_full | A new session hit the configured concurrent limit. Each retry can increment this count. |
| sessions_created | The relay accepted a new HELLO. |
| ws_upgrades | The relay accepted the WebSocket upgrade. This does not confirm delivery to the device. |
| ws_disconnected | A socket closed while still attached. This includes normal client departures. |
| ws_timeouts | The relay missed inbound messages and pongs for 50 seconds. |
| ws_rejected | A WebSocket message failed validation or exceeded flow-control limits. |
| peers_full | The public connection budget was exhausted. |
| ws_handshake_rejected | A recognized WebSocket upgrade request was refused. |
| ws_attach_timeouts | A multiplexed session received no upgrade within 30 seconds or an attached lane timed out waiting for OPEN. |
| ws_pauses | A WebSocket message waited for backend write capacity. |
| ws_wait_timeouts | A blocked message exceeded the 30-second wait budget. |
| ws_drain_timeouts | A closing WebSocket could not drain within five seconds. |
| backend_dial_failed | A backend TCP connection could not be established. |
| streams_opened | The relay initiated a TCP connection to the backend. |
| bytes_up, bytes_down | Bytes written to the backend and queued from the backend, respectively. |

Counters overlap. A JavaScript report is optional and untrusted. The relay accepts at most one fixed code per live, unused bootstrap. An absent report cannot confirm execution. No exception text is collected.

The default header count limit is 64. Use `HTTP_HEADERS=96 bash webproxy/build.sh` to change it within 16–256 for all Mongoose callers. The 16 KiB request header size limit remains.
Closing a session immediately retires its bootstrap. A duplicate HELLO for a
live session can still return the original session within the token lifetime.

### Applying the relay update

Back up local source changes. Overlay the files on the matching source checkout.
Run these commands from its root for a standard systemd installation. The upgrade command restarts affected services. A relay restart disconnects active users. The carrier, tag and existing links are retained.

```bash
bash webproxy/build.sh &&
sudo ./webproxy/build/webproxyctl upgrade
```

For a separate carrier comparison during a maintenance window, use the installed
controller. Each switch restarts the relay and disconnects active WEB users.
Keep the same device, network, hostname and profile throughout the comparison.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl carrier https
sudo bash webproxy/webproxy-check.sh 30
sudo /opt/mtproxy-web/bin/webproxyctl carrier websocket
```

HTTPS and WebSocket both use the same session request. If that request fails,
changing the carrier cannot bypass the problem. Keep private links and raw logs
out of shared diagnostic output.

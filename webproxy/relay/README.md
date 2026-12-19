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
matches are approximate. Caddy may log multiple hostnames and the original relay
may buffer output. An empty journal count cannot prove that the request succeeded.

| Counter change | Meaning |
| --- | --- |
| bridge_issued | A request matched a profile and the relay allocated a bootstrap token. |
| headers_over_30 | A recognized relay request had 31–64 headers. Older builds would reject that count. |
| bootstrap_full | All 4096 bootstrap slots were occupied. Unused tokens expire after two minutes. |
| session_full | A new session hit the configured concurrent limit. Each retry can increment this count. |
| sessions_created | The relay accepted a new HELLO. |
| ws_upgrades | The relay accepted the WebSocket upgrade. This does not confirm delivery to the device. |
| ws_disconnected | A socket closed while still attached. This includes normal client departures. |
| ws_timeouts | The relay missed inbound messages and pongs for 50 seconds. |
| ws_rejected | A WebSocket message failed validation or exceeded flow-control limits. |
| peers_full | The public connection budget was exhausted. |
| ws_handshake_rejected | A recognized WebSocket upgrade request was refused. |
| ws_attach_timeouts | A multiplexed session received no upgrade within 30 seconds. |
| ws_pauses | A WebSocket message waited for backend write capacity. |
| ws_wait_timeouts | A blocked message exceeded the 30-second wait budget. |
| ws_drain_timeouts | A closing WebSocket could not drain within five seconds. |
| backend_dial_failed | A backend TCP connection could not be established. |
| streams_opened | The relay initiated a TCP connection to the backend. |
| bytes_up, bytes_down | Bytes written to the backend and queued from the backend, respectively. |

The header count limit is 64. The 16 KiB request header size limit remains.
Closing a session immediately retires its bootstrap. A duplicate HELLO for a
live session can still return the original session within the token lifetime.

### Applying the relay update

Back up local source changes. Overlay the files on the matching source checkout.
Run these commands from its root for a standard systemd installation. The existing
upgrade command restarts the WEB backend and relay and may restart dashboards.
Active WEB users will reconnect. The carrier, tag and existing links are retained.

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

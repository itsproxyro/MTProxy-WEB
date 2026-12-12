# Telegram WEB relay in C

The relay implements the [Telegram WEB v1 wire protocol](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/PROTOCOL.md) with HTTP polling, independent HTTP lanes, WebSockets and independent WebSocket lanes. Caddy terminates public TLS. The C program binds to loopback and opens a separate loopback connection to MTProxy for each logical stream. The bridge script is embedded in the binary during the build.

The default launcher generates the JSON configuration and loads the relay via systemd. The binary also accepts `-config FILE`, `-profiles-file FILE` and `-check` for configuration management. Upgrades can reuse the existing profiles, client secret, token key, Caddyfile and listeners. Active sessions reconnect when the relay restarts.

Build and test from the project root.

```bash
bash webproxy/build.sh
bash tests/check.sh
```

The checks exercise plain and dd bridge authentication, HTTP polling and replay, encrypted PING/PONG, WebSocket enqueue failure and buffer cleanup. See [local checks](../../README.md#reproducible-local-checks) for dependencies and optional deployment tests. The loopback listener uses bounded buffers and finite limits. A custom public HTTP origin can stream responses. Requests handled by the relay fit within its 3 MiB receive buffer.

The networking library in `vendor` is [Cesanta Mongoose v7.24](https://github.com/cesanta/mongoose/tree/91b87a6bd8568f101680d4fc0db3d8773f74eb6c), distributed under its GPLv2 terms. See [LICENSE](vendor/LICENSE) and [COPYING](vendor/COPYING).

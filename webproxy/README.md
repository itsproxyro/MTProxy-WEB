# Telegram WEB Proxy

Caddy terminates HTTPS on a dedicated hostname. The C relay forwards logical streams to a separate MTProxy backend on loopback. Existing native proxy instances and `tg://proxy` URLs can continue using their existing listeners. Keep client links, dashboard URLs and configuration backups private.

See [validation and deployment checks](VALIDATION.md) for test results, limitations and device diagnostics.

## Start WEB

Use Debian or Ubuntu amd64 with systemd, APT and a local filesystem that supports atomic directory exchange. The server needs access to Telegram, package repositories and its certificate authority. Point the hostname's A record directly at your public IPv4. Any AAAA record must reach the same server. Reserve TCP 80 and 443 for Caddy. If a native listener already occupies port 443, use a separate host or move that listener and update its links.

Run this from the checkout root with your own hostname. Omit `--enable-dd` to install only the default plain profile.

```bash
sudo bash webproxy/start.sh webproxy.example.com --theme privacy --enable-dd
```

On first start the command checks DNS, detects NAT, prepares dependencies, builds the programs, installs services and waits for the site over trusted HTTPS before printing links. Use `--public-ip PUBLIC_IPV4` or `--nat-info LOCAL_IPV4:PUBLIC_IPV4` to override address detection. The default HTTPS wait is 90 seconds. Set `--https-wait SECONDS` to a value from 1 to 600.

The bundled sites are `stillwater`, `formline`, `signal-room` and `privacy`. If you omit `--theme` a theme is selected at random on first start. All assets are local. See [sites and credits](sites/README.md).

## Multiple WEB workers

Start with the default single relay on small hosts. The following example configures 40 relay workers, up to 3,000 sessions per relay worker and 12 workers for the dedicated WEB backend. Treat those as configuration limits. Validate them under your workload before promoting the deployment.

```bash
sudo bash webproxy/start.sh webproxy.example.com --theme privacy --enable-dd \
  --carrier websocket --workers 40 --max-sessions 3000 \
  --backend-workers 12 --backend-port-start 18300
```

For an existing deployment, build the updated checkout and use its controller. Leave out `--carrier` to preserve the current carrier. Moving to this layout restarts the WEB relay and backend. Clients on the existing WEB relay reconnect. Test on a separate host before scheduling that restart for a busy deployment.

```bash
bash webproxy/build.sh
sudo ./webproxy/build/webproxyctl upgrade --enable-dd --carrier websocket \
  --workers 40 --max-sessions 3000 --backend-workers 12 --backend-port-start 18300
```

| Option | Scope |
| --- | --- |
| `--workers N` | One to 64 relay workers. One is the default. |
| `--worker-port PORT` | Loopback port of the first additional worker. Defaults to `18200`. With 40 workers and the default ports, the relay uses `18180` and `18200–18238`. |
| `--max-sessions N` | Per-relay-worker ceiling from one to 4,096. Defaults to 128. |
| `--backend-workers N` | Zero to 32 workers in the dedicated loopback MTProxy backend. Zero uses the original 4,096-connection limit on a single process. A positive value sets a 16,384-connection limit per backend worker. |
| `--backend-port-start PORT` | First additional WEB backend listener. Set this to `0` for one backend port. In the example the backend uses `12398` and `18300–18338` to spread loopback connections across destination ports. |

Caddy distributes initial bridge requests and routes each bridge's API and WebSocket connections back to its relay worker. A worker owns its sessions for their lifetime. Worker crashes and stalled event loops are handled independently with bounded restart backoff. Sessions owned by the affected worker reconnect. `/readyz` responds when a worker can accept sessions. Loopback `/metrics` includes aggregate gauges, ready worker count and restart count. `bash webproxy/webproxy-check.sh` shows the relay processes and collects a metrics sample. Use `--caddyfile` and `--caddy-admin` on upgrade or rollback if your installation uses different Caddy paths or addresses.

### Cloudflare with dd

On a fresh install keep the hostname's A record **DNS only** until `start.sh` verifies HTTPS and Caddy has a valid origin certificate. Then set the record to **Proxied**. Set SSL/TLS to **Full (strict)** and keep **WebSockets** enabled. On an existing installation with a valid origin certificate, the upgrade can run with the record already proxied. Keep cache overrides and JavaScript rewriting off for bridge responses and for `/.mtproxy-web/*` carrier paths. Keep the carrier paths on the same public hostname as the bridge.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl check --websocket --secret-mode dd
sudo /opt/mtproxy-web/bin/webproxyctl link --secret-mode dd
```

The WebSocket probe should report `CF-Ray present` and `WebSocket HTTP 101`. It tests a session and transport ping/pong. Open the printed link in a WEB-capable Telegram client to verify actual Telegram traffic.

Rerun start from a trusted checkout to build, upgrade an existing deployment and retry the certificate check. Changed services may restart. The installed hostname, site, settings and secrets are retained.

```bash
sudo bash webproxy/start.sh webproxy.example.com
sudo /opt/mtproxy-web/bin/webproxyctl check --public
```

## Prepare and use an existing website

For a custom site, use the following sequence on a fresh host. The first line runs `prepare`, installs Caddy if needed, and builds the four programs. The second copies your static site, which must contain `index.html`. Use `--site-upstream http://127.0.0.1:3000` in place of `--site-dir` to forward to a local HTTP origin.

```bash
sudo bash webproxy/install.sh
sudo ./webproxy/build/webproxyctl install --domain webproxy.example.com --site-dir /srv/webproxy-public --enable-dd
sudo /opt/mtproxy-web/bin/webproxyctl check --public
```

| Install option | Purpose |
| --- | --- |
| `--caddyfile /path/to/Caddyfile` | Active Caddyfile, normally `/etc/caddy/Caddyfile` |
| `--caddy-admin 127.0.0.1:2019` | Caddy admin address |
| `--ports 18180 18181 12398` | Relay, admin and backend loopback ports |
| `--stats-port 18888` | Exact backend statistics port. Automatic selection tries 8888 and then 18888. |
| `--nat-info LOCAL_IPV4:PUBLIC_IPV4` | Explicit NAT mapping for the backend |
| `--carrier https` | Initial carrier mode |
| `--proxy-tag TAG` | 32 hexadecimal digits issued by [@MTProxybot](https://t.me/MTProxybot) |

The installer validates the candidate Caddyfile before activation. Supply any environment variables used by your Caddyfile. Keep the request-read timeout above the relay's 25-second long poll. Exclude bridge query strings and authorization headers from logs.

## Upgrade

Use the updated checkout, including its new controller and systemd templates. Keep a private backup of your installation and SQLite state before upgrading. The full build explicitly requires the SQLite, json-c and libcurl development packages.

```bash
sudo apt-get update
sudo apt-get install -y build-essential git curl ca-certificates openssl libssl-dev zlib1g-dev libsqlite3-dev libjson-c-dev libcurl4-openssl-dev
bash webproxy/build.sh
sudo ./webproxy/build/webproxyctl upgrade
sudo systemctl cat mtproxy-web-refresh.service
sudo systemctl status mtproxy-web-refresh.timer --no-pager
sudo /opt/mtproxy-web/bin/webproxyctl check --public
```

Use `--enable-dd` to add a dd profile. Upgrades retain existing credentials and settings by default. The worker options update the managed Caddy routes when the relay pool changes. Optional changes include `--theme NAME`, `--stats-port PORT`, `--carrier MODE`, `--proxy-tag TAG` and `--clear-proxy-tag`. Use `-P TAG` on start to set a sponsor tag. The launcher passes `WEB_PROXY_TAG` to the WEB backend with `-P`.

Upgrade installs the compiled controller, migrates the backend credentials and replaces the installed refresh service. The original timer retains its schedule. Its service now runs `/opt/mtproxy-web/bin/webproxyctl refresh`. The controller validates staged settings, restarts affected services and verifies readiness and running executables. A relay restart disconnects clients. Existing dashboard services use `mtproxy-stats` directly. On a handled failure the controller restores the prior files and service states. Keep an independent backup for machine failure or a forced kill during software upgrade.

To restore the last changed software release, use the new checkout after upgrading. The controller verifies the saved files and refuses to overwrite later edits to those files. The command consumes the saved release. It does not restore SQLite history or a Telegram credential refresh.

```bash
sudo ./webproxy/build/webproxyctl rollback-software
sudo /opt/mtproxy-web/bin/webproxyctl check --public
```

## Links and readiness

```bash
sudo /opt/mtproxy-web/bin/webproxyctl link --secret-mode plain
sudo /opt/mtproxy-web/bin/webproxyctl link --secret-mode dd
sudo /opt/mtproxy-web/bin/webproxyctl check
sudo /opt/mtproxy-web/bin/webproxyctl check --public
sudo journalctl -u mtproxy-web-backend -u mtproxy-web-relay -n 50 --no-pager
```

Each enabled profile prints both `tg://webproxy` and `https://t.me/webproxy`. Plain is the default. On an existing plain deployment, run `upgrade --enable-dd` once to add dd. Both links use the same backend and 16-byte `-S` key. The relay derives the dd bridge capability from all 17 bytes, including the initial `dd` byte. A 16-byte key beginning with `dd` or `ee` remains a plain key. Profiles accept hex and canonical Base64URL with correct padding or no padding. For Fake TLS, use a [native transport modes](../README.md#native-transport-modes).

The relay serves `/healthz` and `/readyz` on its loopback admin port. Readiness checks the backend listener and upstream RPC readiness for configured profiles. Manually managed profiles need `backend_stats` set to the backend's loopback stats address and `--http-stats -p PORT` on that backend. The controller also checks fresh backend counters. The public check adds trusted HTTPS. To verify end-to-end traffic, open each link in a WEB-capable Telegram client and send and receive a file.

## Dashboard

Run these commands after WEB installation or upgrade. Each native process needs `--http-stats` and its own `-p` port.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl stats enable
sudo /opt/mtproxy-web/bin/webproxyctl stats link
```

The browser URL is `https://webproxy.example.com/stats/<key>/`. The key grants access to the raw reports as well as the dashboard. Use `--rotate` with the relevant enable command to replace it. Custom Caddy installations can pass `--caddyfile` and `--caddy-admin`. The public site and the private dashboard share Caddy. Raw statistics and relay administration remain on loopback.

Automatic discovery is the initial choice. The first command below pins one native listener. Rerunning enable without a port preserves the pin. The last command explicitly resumes automatic discovery.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl stats enable --native-port 8888
sudo /opt/mtproxy-web/bin/webproxyctl stats enable
sudo /opt/mtproxy-web/bin/webproxyctl stats enable --native-port auto
```

To also request an HTTPS route on a public IPv4 address, add `--ip PUBLIC_IPV4`. Short-lived IP certificates require Caddy 2.11 or later and public TCP 80. The optional `--update-caddy` flag allows an update of packaged Caddy using its signed APT repository. The domain route works while the IP certificate is being issued.

For standalone HTTP, use the checkout controller on a native-only machine or the installed controller alongside WEB. The HTTP dashboard listens on all IPv4 interfaces. The optional `--ip` selects the address printed in its URL. Restrict access to trusted networks because HTTP exposes the secret path in transit. The port and native pin persist across enables. On native-only hosts `stats enable` also selects standalone mode.

```bash
sudo ./webproxy/build/webproxyctl stats enable-http --port 8080 --native-port 8888
sudo ./webproxy/build/webproxyctl stats link
sudo ./webproxy/build/webproxyctl stats enable-http --native-port auto
```

Both service units run the C `mtproxy-stats` executable with `--config` and `--assets`, a systemd credential named `dashboard.key`, and a persistent state directory. The HTTPS service also reads `--backend-env`.

- The first dashboard section shows unique native client IPs with two-way traffic. Capacity details list open client TCP connections for native and WEB backends. Upstream sockets, WEB Relay sessions and streams have their own counters.
- Native client IPs are sampled from established Linux TCP sockets on the discovered `-H` ports. The two-way column requires received and acknowledged outgoing TCP payload on the same open socket. The total counts each IP once across ports and workers, including IPv4-mapped IPv6 addresses. Shared public IPs may represent several clients. The dashboard publishes counts and the sample timestamp.
- The current UTC hour and 23 prior hours show sample mean, sampled peak, sample count and missing 30-second intervals. Missing slots include downtime and time before collection began. Earlier hourly records use their stored counts. Each new slot is recorded at most once per source, including across restarts.
- A complete zero is a sample. Worker counts must match the configured total. Incomplete reports are unavailable. A partial native total is excluded from history.
- Failure deltas compare successive successful source reports. The relay reports stream rejections. Last increase is the time a change was observed. Counter decreases, worker replacement and process changes reset the baseline. These observations and last successful updates live in memory. Hourly connections persist in SQLite.

## Carrier and limits

`https` is the compatibility default. The other choices are `https-lanes`, `websocket` and `websocket-lanes`. Switching restarts the relay and keeps existing links.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl carrier https-lanes
sudo /opt/mtproxy-web/bin/webproxyctl carrier https
```

`max_sessions` defaults to 128 and is set per relay worker. At the limit, new sessions receive HTTP 503 with `Retry-After: 1`. Each worker allows 128 streams per session, 4,096 live streams and up to 3,072 public HTTP or WebSocket peers or three times its session limit, whichever is greater. Each stream uses one backend TCP socket. An HTTP origin can use additional sockets. The relay unit reserves 32,768 descriptors per process. Accounted carrier buffers are limited to 32 MiB per session and 512 MiB per worker. Monitor `tproxy_sessions_active`, `tproxy_streams_active` and `tproxy_buffered_bytes` before raising limits.

## Testing a multiplexed WebSocket deployment

For an existing installation, keep the same carrier and credentials. To set a
session limit during upgrade, use the newly built controller. Back up the
installation before upgrading. A change to the session limit restarts the relay and disconnects users.
Omit the option to preserve the current limit.

```bash
bash webproxy/build.sh &&
sudo ./webproxy/build/webproxyctl upgrade --max-sessions 512
```

With the carrier set to `websocket`, run both checks from the server.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl check --websocket --origin
sudo /opt/mtproxy-web/bin/webproxyctl check --websocket
sudo bash webproxy/webproxy-check.sh 30
```

The first probe pins the domain to 127.0.0.1 and requires a trusted certificate
at Caddy. The second uses system DNS. Each opens a short-lived root-path session,
checks WELCOME and HTTP 101, verifies the negotiated subprotocol, exchanges a ping
and pong, and requests cleanup. Add `--secret-mode dd` for an enabled dd profile.
The probe does not log tokens or transfer Telegram messages. Check for CF-Ray on
the public response. A private origin CA might only be trusted by the edge.

For first installation the launcher checks the direct A record. After the site
and its TLS certificate are ready you can test the proxied hostname. Keep
WebSockets enabled and use Full (strict) with a valid origin certificate. Avoid
cache overrides and script rewriting for the bridge query and carrier routes.
Review Cloudflare events for the initial requests if only the public check fails.
Keep raw logs, bridge URLs and session headers private.

A session represents a client transport. Multiple logical streams share it.
Watch stream usage as well as sessions. The original single-process WEB backend has a 4,096 connection cap.
Leave reserve for bursts. A single WebSocket loss still requires the affected
client to reconnect. The relay never replays previously sent WebSocket messages.

## Refresh and rollback

The daily timer uses the same command as manual refresh. Run rollback only to restore the previous Telegram routes and upstream key after a changed refresh.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl refresh
sudo /opt/mtproxy-web/bin/webproxyctl rollback
sudo /opt/mtproxy-web/bin/webproxyctl check
```

Both downloads are staged and checked together with the native `--check-config --aes-pwd` parser. A directory exchange switches the pair. Systemd loads one credential containing both files, so a concurrent start sees a single generation. A running backend restarts and must become ready. If it fails, the previous pair is restored and rechecked. A stopped backend loads the pair on its next start.

The last confirmed pair is retained under `/etc/mtproxy-web/telegram.previous`. If refresh is killed during activation, rerun `refresh` to recover an outstanding transaction. When it reports recovery, run it again to retry the download. The rollback command applies to Telegram credentials only. Software upgrades have their own automatic rollback on handled errors.

## Stop WEB

Remove only the exact line `import /etc/mtproxy-web/Caddyfile` from the active Caddyfile, validate and reload it, then disable the installed WEB units. Omit the stats service if unused. The original snapshot is at `/etc/mtproxy-web/Caddyfile.before`.

```bash
sudo caddy validate --config /etc/caddy/Caddyfile --adapter caddyfile
sudo caddy reload --config /etc/caddy/Caddyfile --adapter caddyfile
sudo systemctl disable --now mtproxy-web-stats.service mtproxy-web-refresh.timer mtproxy-web-relay.service mtproxy-web-backend.service
```

See [relay details](relay/README.md) and the [pinned WEB protocol](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/PROTOCOL.md).

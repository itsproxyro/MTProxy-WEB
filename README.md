# MTProxy-WEB

Run a native Telegram MTProto proxy, add a WEB proxy behind Caddy, or do both. The optional browser dashboard shows connected client IPs and TCP statistics.

- [Native proxy](#native-proxy) for `tg://proxy` links.
- [WEB proxy](#web-proxy) for `tg://webproxy` links.
- [Statistics](#statistics) for local counters and browser access.

## Get the source

Use an amd64 server running Debian or Ubuntu.

```bash
sudo apt-get update
sudo apt-get install -y git ca-certificates
git clone https://github.com/itsproxyro/MTProxy-WEB.git
cd MTProxy-WEB
```

## Native proxy

### 1. Build

```bash
sudo apt-get install -y build-essential curl openssl libssl-dev zlib1g-dev
make -j "$(nproc)"
```

### 2. Prepare the configuration

These commands save the Telegram configuration and generate a client secret on first run. When migrating, place your existing 32-hex-digit client secret in `~/mtproxy-config/client-secret` to keep your links working.

```bash
CONFIG_DIR="$HOME/mtproxy-config"
umask 077
mkdir -p "$CONFIG_DIR"
curl -fsSL https://core.telegram.org/getProxySecret -o "$CONFIG_DIR/proxy-secret"
curl -fsSL https://core.telegram.org/getProxyConfig -o "$CONFIG_DIR/proxy-multi.conf"
test -s "$CONFIG_DIR/client-secret" || openssl rand -hex 16 > "$CONFIG_DIR/client-secret"
```

### 3. Start the proxy

Allow inbound TCP on the client port you choose. If you also run Caddy on this server, choose a separate native port such as `8443` and use it in both `-H` and your Telegram links.

```bash
CONFIG_DIR="$HOME/mtproxy-config"
sudo ./objs/bin/mtproto-proxy -u nobody -H 443 -p 8888 --http-stats \
  -S "$(cat "$CONFIG_DIR/client-secret")" \
  --aes-pwd "$CONFIG_DIR/proxy-secret" "$CONFIG_DIR/proxy-multi.conf"
```

`-H 443` is the public client port. `-p 8888` is the local statistics port. This command runs in the foreground. For service startup, IPv6, workers and limits, see the [advanced native setup](#advanced-native-setup).

### 4. Print a Telegram link

In a second terminal, set `SERVER` to your public IPv4 or hostname and `PORT` to the value used with `-H`.

```bash
SERVER=proxy.example.com
PORT=443
SECRET=$(cat "$HOME/mtproxy-config/client-secret")
printf 'tg://proxy?server=%s&port=%s&secret=%s\n' "$SERVER" "$PORT" "$SECRET"
```

To add a sponsor tag, register the proxy with [@MTProxyBot](https://t.me/MTProxyBot) and put `-P YOUR_TAG` before `--aes-pwd` in the start command. For `dd` and `ee` links, see [native transport modes](#native-transport-modes).

## WEB proxy

Use a hostname pointing to the server and reserve TCP `80` and `443` for Caddy. From the checkout root, run the following with your hostname.

```bash
sudo bash webproxy/start.sh webproxy.example.com
```

The installer sets up the WEB relay, a separate local MTProxy backend and a public site. It prints your `tg://webproxy` and `https://t.me/webproxy` links once HTTPS is ready. For requirements, themes and upgrades, see the [WEB guide](webproxy/README.md).

## Statistics

Read the local counters for the native example.

```bash
curl -fsS http://127.0.0.1:8888/stats
```

For a browser dashboard, use a systemd server with the native build dependencies installed. Run these commands from the checkout root.

```bash
sudo apt-get install -y libsqlite3-dev
make -C webproxy/relay stats
sudo bash webproxy/stats.sh
```

The command prints a private URL on port `8080` by default. The dashboard discovers native instances with local HTTP stats enabled and shows connected IPs and hourly TCP samples. Use the HTTP dashboard on a trusted network. For HTTPS and WEB relay statistics, see the [WEB dashboard guide](webproxy/README.md#dashboard).

## Advanced native setup

<details>
<summary>Run as a systemd service</summary>

This example uses `/opt/MTProxy-WEB` as the checkout and `/etc/mtproxy-native` for configuration. Set the paths and ports to match your installation. Use a different local stats port for each native instance.

Create `/etc/mtproxy-native.env` with mode `0600` and set your existing client secret.

```ini
MTPROXY_SECRET=YOUR_32_HEX_DIGIT_CLIENT_SECRET
```

Save the following as `/etc/systemd/system/mtproxy-native.service`.

```ini
[Unit]
Description=Native Telegram MTProto proxy
Wants=network-online.target
After=network-online.target

[Service]
Type=simple
WorkingDirectory=/opt/MTProxy-WEB
EnvironmentFile=/etc/mtproxy-native.env
ExecStart=/opt/MTProxy-WEB/objs/bin/mtproto-proxy -u nobody -H 443 -p 8888 --http-stats -S ${MTPROXY_SECRET} --aes-pwd /etc/mtproxy-native/proxy-secret /etc/mtproxy-native/proxy-multi.conf
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

If the proxy already runs in a terminal, release its listener before starting a service on the same port. Moving a listener this way reconnects clients.

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now mtproxy-native.service
sudo systemctl status mtproxy-native.service --no-pager
```

</details>

<details>
<summary>Native options, capacity and worker recovery</summary>

| Option | Purpose |
| --- | --- |
| `-H 443` | Public client listener. A comma-separated list opens several client ports. |
| `-p 8888 --http-stats` | Local HTTP statistics on `127.0.0.1:8888`. |
| `-6` | Enable a dual-stack native listener. |
| `-P TAG` | Use the 32-hex-digit tag issued by [@MTProxyBot](https://t.me/MTProxyBot). |
| `-M 4` | Run four workers with a supervisor. `-M 0` runs a single process. |
| `--worker-stall-policy report` | Report loss of worker progress. Opt in to `restart` for automatic recovery. |
| `-C 0` | Disable the per-worker client quota. `-c` and the OS descriptor limit still apply. |

For the full list, run `./objs/bin/mtproto-proxy --help` from the checkout root.

**Capacity and worker recovery**

- `-C` caps accepted client TCP connections across the `-H` listeners of each worker. Leave room below the effective `-c` ceiling for upstream connections, statistics and internal descriptors. The compiled per-process ceiling is 65,536 descriptors, subject to `RLIMIT_NOFILE`.
- `--msg-buffers-size` sets the message-buffer pool budget per process. Worker counts multiply that budget. Kernel socket buffers and other allocations are tracked separately.
- With `-M`, the supervisor starts a replacement if a worker exits. The failed worker's connections close and other workers continue serving. Repeated failures extend the retry delay from one second to at most 32 seconds.
- The supervisor checks main-loop and engine progress every five seconds. A loop must be at least 15 seconds behind on two checks before the worker is marked stalled. The default policy reports the stall and allows the worker to recover. With `--worker-stall-policy restart`, both loops must remain stalled through another check. Each slot gets at most one automatic stall restart for the lifetime of the supervisor. This closes that worker's open connections.
- When a worker fills its descriptor table, its listeners pause accepting until there is room again. Workers with available descriptors continue to accept from the shared backlog.
- `/stats` shows the descriptor ceilings, `EMFILE` and `ENFILE` accept failures, buffer allocation failures, and the cumulative and maximum durations of pressure-driven LRU passes. Worker totals represent the workers sampled from the current generation.
- `/stats` reports the supervisor PID, worker PIDs, sampling status and client counts for the sampled workers. `workers_stats_partial` is `1` when a worker is restarting or its sample is stale. `active_client_connections` counts accepted `-H` sockets. The inbound count and upstream counts are reported separately.

</details>

<details>
<summary>Configuration checks and dashboard updates</summary>

From the checkout root, validate the upstream key and routes before starting or updating a native instance.

```bash
CONFIG_DIR="$HOME/mtproxy-config"
./objs/bin/mtproto-proxy --check-config \
  --aes-pwd "$CONFIG_DIR/proxy-secret" "$CONFIG_DIR/proxy-multi.conf"
```

For an update, download both files to a staging directory and point the check at that pair. Keep a copy of the working configuration before switching and restarting the instance. Keep the client secret and Telegram route files outside `objs/` so a clean build can remove that directory safely.

**Standalone dashboard**

On a native-only checkout, build the dashboard with `make -C webproxy/relay stats` and deploy it with `sudo bash webproxy/stats.sh`. The script updates the dashboard binary, page and service when their source files change. It keeps the private URL, configuration and SQLite history. The dashboard uses port `8080` by default.

The headline shows unique native client IPs with two-way TCP traffic. A shared public IP may represent several clients. TCP connections are shown under capacity details and in hourly history. Automatic discovery can read statistics on IPv4 and IPv6 loopback. During worker recovery, the dashboard shows the connection totals from the sampled workers and flags the sample as incomplete. Hourly history records complete samples.

The dashboard collects discovery, client IPs, and Linux process resources on background threads at most once every 30 seconds per collector. The resource snapshot reports per-process RSS, PSS, and descriptor utilization, the sum of worker RSS, and the PSS of the supervisor, statistics process, and workers together. The worker RSS sum can count shared pages more than once. The JSON also exposes system file-handle limits and memory pressure where Linux makes them available. Missing or inaccessible metrics are shown as unavailable. Process-group PSS covers the proxy processes and excludes kernel socket buffers.

For HTTPS and WEB statistics, see the [WEB dashboard guide](webproxy/README.md#dashboard).

</details>

### Native transport modes

<details>
<summary>Configure native dd and ee links</summary>

For native padded intermediate transport, prefix the client link secret with `dd` and pass the original 32 hex digits to `-S`. The proxy appends 0 to 3 bytes of padding to ordinary responses in this mode.

`--transport-profile adaptive` is an optional native transport setting. Pass it before the configuration filename during startup. Existing links work with both `adaptive` and the default `standard` profile.

**Dedicated native ee listener**

Use a separate listener for native Fake TLS (`ee`). Choose an HTTPS origin you operate for `-D`, with an address separate from the proxy so fallback connections can reach it. Use `-M 0` to share the replay cache across connections on that listener.

The example uses a separate client port `9443` and local stats port `8889`. Set `SERVER` and `ORIGIN` to your hostnames.

```bash
CONFIG_DIR="$HOME/mtproxy-config"
SERVER=native.example.com
ORIGIN=origin.example.com
SECRET=$(cat "$CONFIG_DIR/client-secret")
DOMAIN_HEX=$(printf '%s' "$ORIGIN" | od -An -tx1 -v | tr -d ' \n')
printf 'tg://proxy?server=%s&port=9443&secret=ee%s%s\n' "$SERVER" "$SECRET" "$DOMAIN_HEX"
sudo ./objs/bin/mtproto-proxy -u nobody -H 9443 -p 8889 --http-stats \
  -S "$SECRET" -D "$ORIGIN" -M 0 \
  --aes-pwd "$CONFIG_DIR/proxy-secret" "$CONFIG_DIR/proxy-multi.conf"
```

</details>

## Upstream

Based on [Telegram's MTProxy](https://github.com/TelegramMessenger/MTProxy) and the [Telegram WEB relay protocol](https://github.com/telegramdesktop/tproxy-server/blob/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8/PROTOCOL.md). See the [GPLv2](GPLv2) and [LGPLv2](LGPLv2) license files.

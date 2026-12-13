# MTProxy-WEB

Run the native MTProto proxy on its own or add Telegram WEB with a separate loopback backend, the C relay, Caddy and a public site. The optional C dashboard keeps hourly connection history in SQLite. See the [WEB operations guide](webproxy/README.md) for installation, upgrades, links, statistics and recovery.

## Build on Debian or Ubuntu amd64

Run from the checkout root. The native binary needs OpenSSL and zlib. The full build additionally needs the SQLite, json-c and libcurl development packages.

```bash
sudo apt-get update
sudo apt-get install -y build-essential git curl ca-certificates openssl libssl-dev zlib1g-dev libsqlite3-dev libjson-c-dev libcurl4-openssl-dev
make -j "$(nproc)"
bash webproxy/build.sh
```

`make` builds `objs/bin/mtproto-proxy`. The full build produces `mtproto-proxy`, `tproxy-server`, `mtproxy-stats` and `webproxyctl` under `webproxy/build/`. The native startup banner reports the local Git HEAD or `unknown-archive` for an extracted tree with no revision metadata. Removing `objs` deletes everything in it, so keep credentials outside the build tree.

For a native-only setup with the standalone dashboard, use `make -C webproxy/relay stats` to build `mtproxy-stats` separately. It uses the OpenSSL and SQLite development libraries.

## Native proxy

Use a writable checkout and replace `native.example.com` with your address. These commands reserve TCP 443 for Caddy. Reuse your existing 32-hex-digit client key when migrating. Keep the upstream key, client key and links private.

```bash
umask 077
mkdir -p "$HOME/mtproxy-config"
curl -fsSL https://core.telegram.org/getProxySecret -o "$HOME/mtproxy-config/proxy-secret"
curl -fsSL https://core.telegram.org/getProxyConfig -o "$HOME/mtproxy-config/proxy-multi.conf"
test -s "$HOME/mtproxy-config/client-secret" || openssl rand -hex 16 > "$HOME/mtproxy-config/client-secret"
SECRET=$(cat "$HOME/mtproxy-config/client-secret")
SERVER=native.example.com
printf 'tg://proxy?server=%s&port=8443&secret=%s\n' "$SERVER" "$SECRET"
printf 'tg://proxy?server=%s&port=8443&secret=dd%s\n' "$SERVER" "$SECRET"
./objs/bin/mtproto-proxy --check-config --aes-pwd "$HOME/mtproxy-config/proxy-secret" "$HOME/mtproxy-config/proxy-multi.conf"
sudo ./objs/bin/mtproto-proxy -u nobody -p 8888 --http-stats -H 8443 -S "$SECRET" -M 0 --aes-pwd "$HOME/mtproxy-config/proxy-secret" "$HOME/mtproxy-config/proxy-multi.conf"
```

The final command stays in the foreground. Add `-P YOUR_32_HEX_TAG` before `--aes-pwd` to use the tag issued by [@MTProxybot](https://t.me/MTProxybot). Add `-6` for dual-stack clients. Keep the original `-S` value for both native links. Request updated Telegram routes regularly and validate a new pair before replacing the live files.

## Browser statistics over HTTP

After building the statistics binary, run this from the checkout root to start the standalone dashboard on a systemd host and print its private URL.

```bash
sudo bash webproxy/stats.sh
```

New installations discover all native instances running with `--http-stats` and a separate `-p` port. The dashboard uses port 8080 by default. Rerunning the command prints the same private path and preserves the existing configuration and SQLite history. If the server is behind NAT, use the public address in the printed URL. Plain HTTP exposes the key in transit. Limit access to a trusted network.

The dashboard shows unique connected client IPs by native listener port and a deduplicated total. The two-way count includes IPs with at least one established socket that has exchanged TCP payload in both directions. Rebuild with `make -C webproxy/relay stats` and rerun `webproxy/stats.sh` to update an existing standalone dashboard.

For the HTTPS dashboard on a WEB deployment, see the [WEB dashboard guide](webproxy/README.md#dashboard). Raw statistics listeners remain on loopback.

## Capacity and failure recovery

- `-C` caps accepted client TCP connections across the `-H` listeners of each worker. `-C 0` disables that quota. Leave room below the effective `-c` ceiling for Telegram connections, statistics, and internal descriptors. `-c` is bounded by the compiled per-process ceiling of 65,536 descriptors and Linux `RLIMIT_NOFILE`.
- `--msg-buffers-size` sets the message-buffer pool budget per process. Track buffer pressure, accepted client connections, and queue or network drops before tuning the value. Worker counts multiply the pool budget. The pool excludes kernel socket buffers and other process allocations.
- In `-M` mode, the original process supervises the workers and a separate statistics process. A worker exit closes its own connections. The supervisor starts a replacement with a retry delay that grows from one second to at most 32 seconds across repeated failures. Send `SIGTERM` or `SIGINT` to the supervisor to stop the group. `/stats` reports `supervisor_pid`, `workers_running` and individual worker PIDs. The connection section aggregates the current worker processes. `workers_sampled` shows how many workers contributed to the snapshot.
- `--http-stats -p 8888` serves statistics on `127.0.0.1:8888`, including with `-6`. The `-6` option enables the dual-stack client listener. Outbound datacenter sockets use the address family of the configured target.
- `active_client_connections` counts open TCP connections accepted on the `-H` listeners, including with `-C 0`. The loopback stats listener is excluded from this count. In single-process mode, the general `active_inbound_connections` counter also includes requests to the stats listener.
- The number of simultaneous sockets and achievable throughput depend on client traffic, host limits, and usable link speed. Measure traffic and reconnect rate under the expected workload. TCP connections, WEB sessions, and individual users are different units.

## Random padding
Prefix the secret in the client link with `dd` to request padded intermediate transport. Pass the original 32 hex digits to `-S`. The server appends 0 to 3 bytes of transport padding to ordinary responses in this mode.

## Adaptive transport

Use `--transport-profile adaptive` to enable this profile on the native proxy listener. A `dd` or `ee` client uses OpenSSL-generated randomness for outgoing transport padding within the existing 0 to 3 byte range. On an `ee` connection, the server also varies non-final application record payload lengths between 1280 and 1407 bytes when the pending output exceeds 1425 bytes. TCP may segment or coalesce records independently.

For an existing native proxy, keep the same options and append `--transport-profile adaptive` before the configuration filename. Restart with the option omitted or with `--transport-profile standard` to restore the standard profile. Clients use the same `tg://proxy` links when switching profiles.

For Fake TLS (`ee`), start a dedicated native proxy process with `-D DOMAIN` and a 16-byte `-S` secret. The link secret is `ee` followed by the original secret in hex and then the domain encoded in hex. The process becomes TLS-transport only. Use a separate proxy process for bare and `dd` links. Use an HTTPS origin you operate for `DOMAIN` and keep it separate from the proxy address to avoid a fallback loop. Run Fake TLS with `-M 0` so the replay cache is shared by every connection on that instance.

### Dedicated native ee listener

In a separate terminal, use an HTTPS origin you operate. Keep the client key from the native setup. The TLS-only process below uses its own client and stats ports.

```bash
SERVER=native.example.com
ORIGIN=origin.example.com
SECRET=$(cat "$HOME/mtproxy-config/client-secret")
DOMAIN_HEX=$(printf '%s' "$ORIGIN" | od -An -tx1 -v | tr -d ' \n')
printf 'tg://proxy?server=%s&port=9443&secret=ee%s%s\n' "$SERVER" "$SECRET" "$DOMAIN_HEX"
sudo ./objs/bin/mtproto-proxy -u nobody -p 8889 --http-stats -H 9443 -S "$SECRET" -D "$ORIGIN" -M 0 --aes-pwd "$HOME/mtproxy-config/proxy-secret" "$HOME/mtproxy-config/proxy-multi.conf"
```

## Reproducible local checks

Use a non-root account, the development packages above, Node.js 18 or later and the standard Linux build tools. Node is used only for tests. The core checks exercise encrypted local PING/PONG, replays, worker replacement, a dedicated localhost `-D` handshake, WEB vectors, queue accounting and SQLite. The optional IPv6 test opens the normal dual-stack listener on an ephemeral port. Run it on an isolated host.

```bash
bash tests/check.sh
node tests/loopback.mjs . --ipv6
node tests/loopback.mjs . --bench
bash tests/frames.sh .
bash tests/stats-bench.sh .
```

The deployment check also requires Bash, util-linux, jq, the sqlite3 CLI, systemd-analyze, Caddy 2.11 and unprivileged user and mount namespaces. Use a disposable Linux test machine with free test ports in the 32000–32999 range and 18182. The standalone HTTP dashboard briefly listens on all IPv4 interfaces. The test mounts private copies of `/etc`, `/opt` and `/run`. A service harness replaces systemctl, APT, Telegram downloads and upstream readiness. Caddy serves local TLS using its test CA. No Telegram account or external DC is required.

```bash
bash tests/no-python.sh --deploy
TEST_FRESH_DD=1 bash tests/no-python.sh --deploy
```

## Systemd example configuration
1. Create systemd service file (it's standard path for the most Linux distros, but you should check it before):
```bash
nano /etc/systemd/system/MTProxy.service
```
2. Edit this basic service (especially paths and params):
```bash
[Unit]
Description=MTProxy
After=network.target

[Service]
Type=simple
WorkingDirectory=/opt/MTProxy
ExecStart=/opt/MTProxy/objs/bin/mtproto-proxy -u nobody -p 8888 --http-stats -H 443 -S <secret> --aes-pwd proxy-secret proxy-multi.conf
Restart=on-failure

[Install]
WantedBy=multi-user.target
```
3. Reload daemons:
```bash
systemctl daemon-reload
```
4. Test fresh MTProxy service:
```bash
systemctl restart MTProxy.service
# Check status, it should be active
systemctl status MTProxy.service
```
5. Enable it, to autostart service after reboot:
```bash
systemctl enable MTProxy.service
```

## Docker image
Telegram is also providing [official Docker image](https://hub.docker.com/r/telegrammessenger/proxy/).
Note: the image is outdated.

# Telegram WEB Proxy

This package adds a dedicated HTTPS hostname for Telegram's **WEB** proxy type. Caddy terminates HTTPS. The WEB relay forwards the inner MTProxy streams to a separate, loopback-only instance of the supplied MTProxy. Existing native MTProxy users can continue using their current links.

## Requirements

- An x86-64 Ubuntu or Debian server with systemd, APT and Python 3.10 or later. Ubuntu 22.04/24.04 and Debian 12/13 meet these requirements.
- A DNS-only A record for the WEB hostname pointing to the server's public IPv4. Any AAAA record must reach the same server over IPv6.
- Inbound TCP ports 80 and 443 for Caddy and public HTTPS. The installer reports conflicts with existing listeners before installing Caddy. A native MTProxy started with `-H 443` needs a different port and updated native links, or use a separate server for WEB.
- APT access to install the compiler and Caddy if needed. The relay source and assets are included in the repository. The server needs access to its certificate authority and Telegram upstreams.

## Start with one command

From the project directory:

```bash
sudo bash webproxy/start.sh webproxy.example.com
```

Caddy is installed through APT if needed. The command checks DNS, detects the NAT mapping, builds the programs, installs the services and randomly selects one of four responsive English-language public websites. It waits for the selected site to respond over trusted HTTPS before printing the Telegram links. The proxy secret is stored in the local service configuration. Open a link in a Telegram client that supports WEB.

The selected design and client secret persist. Rerun the same command to start an existing deployment or retry after a DNS or certificate issue. Choose `--theme stillwater`, `--theme formline`, `--theme signal-room`, or `--theme privacy` to publish a specific design at the domain root. All template assets are served locally. See [sites/README.md](sites/README.md) for branding and credits.

On hosts with a separate incoming and outgoing public address, set `--public-ip PUBLIC_IPV4` or specify the full mapping with `--nat-info LOCAL_IPV4:PUBLIC_IPV4`. Caddy obtains the certificate once DNS and inbound connectivity are ready. The default HTTPS wait is 90 seconds and can be extended with `--https-wait SECONDS`. The start command checks the A record at initial installation. DNS is managed at your DNS provider.

To install Caddy and build the programs in advance:

```bash
sudo bash webproxy/install.sh
```

The standard Caddy service uses `/etc/caddy/Caddyfile` and the default local admin endpoint. Use the direct installer below for custom paths or an existing public site.

## Use your own public site

After preparing the server, supply a static website with an `index.html`:

```bash
sudo python3 webproxy/webproxyctl.py install \
  --domain webproxy.example.com \
  --site-dir /srv/webproxy-public
```

Replace the example hostname and site directory. Set `--site-upstream http://127.0.0.1:3000` in place of `--site-dir` to use an existing local HTTP origin.

| Option | Purpose |
| --- | --- |
| `--caddyfile /path/to/Caddyfile` | Select the active Caddyfile. The default is `/etc/caddy/Caddyfile`. |
| `--caddy-admin 127.0.0.1:2019` | Override the address of the active Caddy admin API. |
| `--ports 18180 18181 12398` | Set the private relay, admin, and MTProxy backend ports. |
| `--stats-port 8888` | Request an exact loopback stats port. Automatic selection tries 8888, then 18888. |
| `--nat-info LOCAL_IPV4:PUBLIC_IPV4` | Provide the address mapping if the backend runs behind NAT. |
| `--carrier https` | Set the carrier. Supported values include `https`, `https-lanes`, `websocket`, and `websocket-lanes`. |
| `--proxy-tag TAG` | Load the 32-character hexadecimal sponsor tag issued by `@MTProxybot`. |

`webproxy/relay` contains the C implementation of the Telegram WEB relay and the bridge script embedded in its binary. `webproxy/build.sh` compiles both programs from the checkout using the C toolchain and system OpenSSL. Run `python3 -m unittest discover -s webproxy/tests` after building to exercise the installation logic and relay protocol. See [relay/README.md](relay/README.md) for details.

The installer validates the Caddyfile with the added hostname before reloading it. It installs independent units for the relay and backend and a daily Telegram route refresh timer. If the Caddyfile references environment variables, run the installer with the same values that the active Caddy service uses. Keep any Caddy request-read timeout above the relay's 25-second long poll.

## Upgrade an earlier WEB installation

Build the new package, then run:

```bash
bash webproxy/build.sh
sudo python3 webproxy/webproxyctl.py upgrade
```

This preserves the existing hostname, secret, public site, configuration, and Caddyfile. The WEB services restart and clients reconnect. The upgrade also refreshes an existing private dashboard. If validation or startup fails, the previous files are restored. An existing native MTProxy service uses its own binary and launch arguments.

Add `--theme privacy` to the upgrade command to replace the public site with the English-language privacy center. `--theme stillwater`, `--theme formline`, and `--theme signal-room` select the redesigned editorial sites. Template changes keep the hostname and the client secret.

## Configure a sponsor tag

Use the 32-character hexadecimal tag issued by `@MTProxybot` for the sponsored channel. From the project directory, use the same command for a new or existing deployment:

```bash
sudo bash webproxy/start.sh webproxy.example.com -P YOUR_BOT_TAG
python3 webproxy/webproxyctl.py check
```

The tag is stored as `WEB_PROXY_TAG` in `/etc/mtproxy-web/backend.env` and passed to the WEB MTProxy backend with `-P`. On an existing installation, the command updates the backend launcher if needed and restarts the WEB backend with the supplied tag. The client secret and WEB links stay the same. Later starts and upgrades preserve the tag by default. To clear it, run `upgrade --clear-proxy-tag`. Use a WEB-capable Telegram client to verify the sponsored channel itself.

## Connect and check statistics

```bash
sudo /opt/mtproxy-web/bin/webproxyctl.py link
/opt/mtproxy-web/bin/webproxyctl.py check --public
```

### Private browser dashboard

For a native-only dashboard on an IPv4 address over HTTP, see [Browser statistics over HTTP](../README.md#browser-statistics-over-http).

After starting or upgrading WEB, enable the dashboard from the checkout. The dashboard server is written in C and uses SQLite for its hourly history. Native proxy instances are discovered automatically. Start each instance with `--http-stats` and its own `-p` port to collect metrics. Use `--native-port` to pin a single listener.

```bash
sudo apt-get install -y libsqlite3-dev
sudo python3 webproxy/webproxyctl.py stats enable
sudo /opt/mtproxy-web/bin/webproxyctl.py stats link
```

The dashboard highlights `active_client_connections` for the native proxy and WEB backend. This counts open TCP connections on each proxy's client listeners, including across workers. A Telegram client can hold more than one connection. Hourly averages and sampled peaks cover the current UTC hour and the previous 23 hours, using samples collected every 30 seconds even when the dashboard is closed. Blank values indicate missing samples. An incomplete worker snapshot is skipped for the hourly series. The dashboard also includes relay counters and the original outputs with search, copy, and text download. Caddy serves the dashboard over HTTPS. The dashboard reads the discovered stats listeners and the relay admin endpoint on loopback. It shows a card and raw report for each native instance and records the total for complete samples.

To also open the dashboard directly at the server's public IPv4, pass `--ip PUBLIC_IPV4` to `stats enable`. This adds an HTTPS site on TCP 443 and asks Let's Encrypt for a short-lived IP certificate using TCP 80. Use Caddy 2.11 or newer. To let the command update a distro-packaged Caddy through its signed APT repository when needed, pass `--update-caddy`. The domain URL also works while the IP certificate is being issued.

The private URLs share a random key. Treat them like a password. Run the same enable command with `--rotate` to issue new URLs. With a custom Caddy configuration, pass the active `--caddyfile` and `--caddy-admin` if needed.

Open the printed `tg://webproxy` link in a Telegram client that supports **WEB**. On the loopback relay admin port, `/healthz` checks the relay process and `/readyz` requires a reachable client listener and ready upstream RPC connections for every configured profile. `webproxyctl check` also reads fresh backend statistics and `check --public` adds an HTTPS check. Readiness measures the available upstream connections. Client traffic to a specific datacenter can be verified by sending and receiving a file in Telegram.

The built-in installer configures the stats address automatically. Run `upgrade` from the updated checkout to add it to an existing installation. For a manually managed relay profile, set `backend_stats` to the backend's loopback stats address, such as `127.0.0.1:18888`, and start the backend with `--http-stats -p 18888`. A profile without a stats address can still carry traffic and reports unavailable readiness.

```bash
sudo journalctl -u mtproxy-web-backend -u mtproxy-web-relay -n 50 --no-pager
```

### Compare carriers

`https` is the compatibility default. `https-lanes` uses independent request lanes for logical streams and benefits from HTTP/2. Test it if interactive messages slow down during file transfer. The carrier change restarts the WEB relay while retaining the link.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl.py carrier https-lanes
sudo /opt/mtproxy-web/bin/webproxyctl.py carrier https
```

Set the optional integer `max_sessions` in `/etc/mtproxy-web/relay.json` and restart the relay to change its concurrent WEB session limit. It defaults to 128 and accepts 1 through 1024. At the limit, a new session receives HTTP 503 with `Retry-After: 1`. Established sessions continue to use their existing streams.

The relay allows up to 128 streams per session, 4096 active streams globally, and 1024 accepted HTTP or WebSocket peers. Each active stream uses one backend TCP socket, and each connection forwarded to a public HTTP origin can use an additional socket. The packaged relay unit reserves 16,384 descriptors. Its accounted carrier buffers are limited to 32 MiB per session and 512 MiB globally. Socket buffers, HTTP parser buffers and other allocations also use memory. Compare `tproxy_sessions_active`, `tproxy_streams_active` and `tproxy_buffered_bytes` before raising the session limit. Keep bridge query strings and authorization headers out of the public vhost's access logs.

## Refresh Telegram routes and keys

The daily refresh timer validates each changed pair of routes and key using the installed MTProxy parser before writing the files. A successful refresh of a running backend restarts it to load the systemd credentials. Backend TCP streams reconnect after a restart. If startup or readiness fails, refresh restores the previous pair and verifies readiness again. To validate a staged pair without opening listeners, run the native proxy with `--check-config --aes-pwd PROXY_SECRET PROXY_MULTI_CONF`.

## Stop the WEB service

Remove the exact line `import /etc/mtproxy-web/Caddyfile` from the active Caddyfile, then validate and reload that file. Disable the separate WEB units:

```bash
sudo systemctl disable --now mtproxy-web-stats.service mtproxy-web-refresh.timer mtproxy-web-relay.service mtproxy-web-backend.service
```

The pre-install Caddyfile snapshot is at `/etc/mtproxy-web/Caddyfile.before`. Removing only the import preserves any later changes to the active file.

## Upstream references

- [Pinned relay source and deployment model](https://github.com/telegramdesktop/tproxy-server/tree/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8)
- [Telegram Desktop WEB proxy support](https://github.com/telegramdesktop/tdesktop/releases/tag/v7.1.0)

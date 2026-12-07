# Telegram WEB Proxy on Ubuntu

This package adds a dedicated HTTPS hostname for Telegram's **WEB** proxy type. Caddy terminates HTTPS. The WEB relay forwards the inner MTProxy streams to a separate, loopback-only instance of the supplied MTProxy. Existing native MTProxy users can continue using their current links.

## Requirements

- Ubuntu 22.04 or 24.04 on x86-64, with systemd. The native build was verified in Ubuntu 24.04.
- An active Caddy instance with a Caddyfile and an accessible local admin API for reloads.
- A dedicated DNS hostname pointing at that Caddy instance. Telegram's WEB proxy uses public HTTPS port 443. If native MTProxy already occupies port 443 on the same address, place the hostname on an address where Caddy owns port 443.
- A public static website that you own, with an `index.html`, or an HTTP site listening on loopback.
- Build-time outbound access to GitHub and Go. At runtime the native backend needs access to Telegram's upstream servers.

## Build and install

Run these commands from the extracted project root:

```bash
sudo apt-get update
sudo apt-get install -y build-essential libssl-dev zlib1g-dev ca-certificates curl python3

./webproxy/build.sh
sudo ./webproxy/webproxyctl.py install \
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

The build verifies its pinned relay source archive, runs its Go tests, and builds both programs. It uses an installed Go 1.20 or newer when available. Otherwise it downloads a pinned Go release and verifies its checksum. Set `TPROXY_GO=/path/to/go` to select a compiler.

The installer validates the Caddyfile with the added hostname before reloading it. It installs independent units for the relay and backend and a daily Telegram route refresh timer. If the Caddyfile references environment variables, run the installer with the same values that the active Caddy service uses. Keep any Caddy request-read timeout above the relay's 25-second long poll.

## Upgrade an earlier WEB installation

Build the new package, then run:

```bash
sudo ./webproxy/webproxyctl.py upgrade
```

This preserves the existing hostname, secret, public site, configuration, and Caddyfile. The WEB services restart and clients reconnect. If validation or startup fails, the previous executables and backend configuration are restored. An existing native MTProxy service is independent of the upgrade.

## Connect and check statistics

```bash
sudo /opt/mtproxy-web/bin/webproxyctl.py link
/opt/mtproxy-web/bin/webproxyctl.py check --public
curl --fail http://127.0.0.1:8888/stats
```

Use the stats port printed by the installer or the check command. If an existing native proxy already owns port 8888, its endpoint continues to use that port and the WEB backend uses 18888 by default. The native stats listener binds to `127.0.0.1` in both IPv4-only and dual-stack client modes. The relay's separate private admin endpoint is on port 18181 by default.

Open the printed `tg://webproxy` link in a Telegram client that supports **WEB**. The check command verifies the local backend, native stats, the relay, and the HTTPS website. To check upstream Telegram connectivity, open a chat in Telegram and send and receive a file. If HTTPS works but Telegram traffic stalls, check backend reachability to the Telegram servers and the NAT mapping.

```bash
sudo journalctl -u mtproxy-web-backend -u mtproxy-web-relay -n 50 --no-pager
```

### Compare carriers

`https` is the compatibility default. `https-lanes` uses independent request lanes for logical streams and benefits from HTTP/2. Test it if interactive messages slow down during file transfer. The carrier change restarts the WEB relay while retaining the link.

```bash
sudo /opt/mtproxy-web/bin/webproxyctl.py carrier https-lanes
sudo /opt/mtproxy-web/bin/webproxyctl.py carrier https
```

The pinned relay defaults to 128 concurrent WEB sessions. Measure transfer time and connection stability on the client networks you serve before widening a rollout. Keep bridge query strings and authorization headers out of the public vhost's access logs.

## Stop the WEB service

Remove the exact line `import /etc/mtproxy-web/Caddyfile` from the active Caddyfile, then validate and reload that file. Disable the separate WEB units:

```bash
sudo systemctl disable --now mtproxy-web-refresh.timer mtproxy-web-relay.service mtproxy-web-backend.service
```

The pre-install Caddyfile snapshot is at `/etc/mtproxy-web/Caddyfile.before`. Removing only the import preserves any later changes to the active file.

## Upstream references

- [Pinned relay source and deployment model](https://github.com/telegramdesktop/tproxy-server/tree/c8adb8b7c6b7fc46c12ae3acb68be9070c26a8e8)
- [Telegram Desktop WEB proxy support](https://github.com/telegramdesktop/tdesktop/releases/tag/v7.1.0)

# Telegram WEB Proxy

This package adds a dedicated HTTPS hostname for Telegram's **WEB** proxy type. Caddy terminates HTTPS. The WEB relay forwards the inner MTProxy streams to a separate, loopback-only instance of the supplied MTProxy. Existing native MTProxy users can continue using their current links.

## Requirements

- An x86-64 Ubuntu or Debian server with systemd, APT and Python 3.10 or later. Ubuntu 22.04/24.04 and Debian 12/13 meet these requirements.
- A DNS-only A record for the WEB hostname pointing to the server's public IPv4. Any AAAA record must reach the same server over IPv6.
- Inbound TCP ports 80 and 443 for Caddy and public HTTPS. The installer reports conflicts with existing listeners before installing Caddy. A native MTProxy started with `-H 443` needs a different port and updated native links, or use a separate server for WEB.
- Build-time outbound access to APT, GitHub and Go, and runtime access to Telegram upstreams.

## Start with one command

From the project directory:

```bash
sudo bash webproxy/start.sh webproxy.example.com
```

Caddy is installed through APT if needed. The command checks DNS, detects the NAT mapping, builds the programs, installs the services and selects one of three responsive public websites. It waits for the selected site to respond over trusted HTTPS before printing the Telegram links. The proxy secret is stored in the local service configuration. Open a link in a Telegram client that supports WEB.

The selected design and client secret persist. Rerun the same command to start an existing deployment or retry after a DNS or certificate issue. To choose the template when installing, pass `--theme stillwater`, `--theme formline`, or `--theme signal-room`. All template assets are served locally. Photo credits are in [sites/README.md](sites/README.md).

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

The relay is pinned as a Git submodule at `webproxy/tproxy-server`. Run `git submodule update --init` to check out its source. With a ZIP download or an uninitialized submodule, the build uses a checksum-verified archive of the same upstream revision. The build runs the upstream Go tests and builds both programs. It uses an installed Go 1.20 or newer, or downloads a pinned and checksum-verified Go release. Set `TPROXY_GO=/path/to/go` to select a compiler.

The installer validates the Caddyfile with the added hostname before reloading it. It installs independent units for the relay and backend and a daily Telegram route refresh timer. If the Caddyfile references environment variables, run the installer with the same values that the active Caddy service uses. Keep any Caddy request-read timeout above the relay's 25-second long poll.

## Upgrade an earlier WEB installation

Build the new package, then run:

```bash
bash webproxy/build.sh
sudo python3 webproxy/webproxyctl.py upgrade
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

# MTProxy
Simple MTProto proxy. For the optional Telegram WEB proxy, run this from the project directory on a server with a DNS hostname pointing at it:

```bash
sudo bash webproxy/start.sh webproxy.example.com
```

This installs Caddy, builds the native proxy and WEB relay from the included C source, chooses a public website, and prints the Telegram links after HTTPS is ready. See the [WEB Proxy guide](webproxy/README.md) for the private statistics dashboard, DNS, and upgrades.

## Building
Install dependencies, you would need common set of tools for building from source, and development packages for `openssl` and `zlib`.

On Debian/Ubuntu:
```bash
apt install git curl build-essential libssl-dev zlib1g-dev
```
On CentOS/RHEL:
```bash
yum install openssl-devel zlib-devel
yum groupinstall "Development Tools"
```

Build from the extracted project directory. The binary will be in `objs/bin/mtproto-proxy`.

```bash
make && cd objs/bin
```

If the build has failed, you should run `make clean` before building it again.

## Running
1. Obtain a secret, used to connect to telegram servers.
```bash
curl -s https://core.telegram.org/getProxySecret -o proxy-secret
```
2. Obtain current telegram configuration. It can change (occasionally), so we encourage you to update it once per day.
```bash
curl -s https://core.telegram.org/getProxyConfig -o proxy-multi.conf
```
3. Generate a secret to be used by users to connect to your proxy.
```bash
head -c 16 /dev/urandom | xxd -ps
```
4. Run `mtproto-proxy`:
```bash
./mtproto-proxy -u nobody -p 8888 --http-stats -H 443 -S <secret> --aes-pwd proxy-secret proxy-multi.conf
```
... where:
- `nobody` is the username. `mtproto-proxy` calls `setuid()` to drop privileges.
- `443` is the port, used by clients to connect to the proxy.
- `-p 8888 --http-stats` enables the local statistics listener on `127.0.0.1:8888`. Use `curl --fail http://127.0.0.1:8888/stats` or `wget -qO- http://127.0.0.1:8888/stats`. With `-6`, client sockets can accept IPv6 while statistics still use IPv4 loopback.
- `<secret>` is the secret generated at step 3. Also you can set multiple secrets: `-S <secret1> -S <secret2>`.
- `proxy-secret` and `proxy-multi.conf` are obtained at steps 1 and 2.
- Omit `-M` (or use `-M 0`) to run a single process. Each additional worker opens its own connections to Telegram. On a small server, start with a single process and add workers only if measured load requires them.

Also feel free to check out other options using `mtproto-proxy --help`.

5. Generate the link with following schema: `tg://proxy?server=SERVER_NAME&port=PORT&secret=SECRET` (or let the official bot generate it for you).
6. Register your proxy with [@MTProxybot](https://t.me/MTProxybot) on Telegram.
7. Set received tag with arguments: `-P <proxy tag>`
8. Enjoy.

## Capacity and failure recovery

- `-C` caps accepted client TCP connections across the `-H` listeners of each worker. `-C 0` disables that quota. Leave room below the effective `-c` ceiling for Telegram connections, statistics, and internal descriptors. `-c` is bounded by the compiled per-process ceiling of 65,536 descriptors and Linux `RLIMIT_NOFILE`.
- `--msg-buffers-size` sets the message-buffer pool budget per process. Track buffer pressure, accepted client connections, and queue or network drops before tuning the value. Worker counts multiply the pool budget. The pool excludes kernel socket buffers and other process allocations.
- In `-M` mode, the original process supervises the workers and a separate statistics process. A worker exit closes its own connections. The supervisor starts a replacement with a retry delay that grows from one second to at most 32 seconds across repeated failures. Send `SIGTERM` or `SIGINT` to the supervisor to stop the group. `/stats` reports `supervisor_pid`, `workers_running` and individual worker PIDs. Worker counters in aggregate statistics describe the current worker processes.
- `--http-stats -p 8888` serves statistics on `127.0.0.1:8888`, including with `-6`. The `-6` option enables the dual-stack client listener. Outbound datacenter sockets use the address family of the configured target.
- The number of simultaneous sockets and achievable throughput depend on client traffic, host limits, and usable link speed. Measure traffic and reconnect rate under the expected workload. TCP connections, WEB sessions, and individual users are different units.

## Random padding
Due to some ISPs detecting MTProxy by packet sizes, random padding is
added to packets if such mode is enabled.

It's only enabled for clients which request it.

Add `dd` prefix to secret (`cafe...babe` => `ddcafe...babe`) to enable
this mode on client side.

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

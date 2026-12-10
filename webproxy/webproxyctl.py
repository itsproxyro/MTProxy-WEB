#!/usr/bin/env python3
"""Install and manage the independent WEB Proxy services on Ubuntu."""

import argparse
import contextlib
import fcntl
from http.client import HTTPException
import ipaddress
import json
import os
from pathlib import Path
import platform
import re
import secrets
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlencode, urlsplit
from urllib.request import ProxyHandler, build_opener


CONFIG = Path("/etc/mtproxy-web")
APP = Path("/opt/mtproxy-web")
UNIT_DIR = Path("/etc/systemd/system")
BACKEND = "mtproxy-web-backend.service"
RELAY = "mtproxy-web-relay.service"
TIMER = "mtproxy-web-refresh.timer"
DASHBOARD = "mtproxy-web-stats.service"
STATS_BINARY = "mtproxy-stats"
HTTP_DASHBOARD = "mtproxy-stats.service"
HTTP_CONFIG = Path("/etc/mtproxy-stats")
HTTP_APP = Path("/opt/mtproxy-stats")
UNITS = (BACKEND, RELAY, "mtproxy-web-refresh.service", TIMER)
TELEGRAM_FILES = {
    "proxy-secret": "https://core.telegram.org/getProxySecret",
    "proxy-multi.conf": "https://core.telegram.org/getProxyConfig",
}
CARRIERS = ("https", "https-lanes", "websocket", "websocket-lanes")
BINARIES = ("tproxy-server", "mtproto-proxy")
SCRIPTS = ("run-backend.sh", "webproxyctl.py")
SOURCE = Path(__file__).resolve().parent
DEFAULT_CADDYFILE = Path("/etc/caddy/Caddyfile")
THEMES = ("stillwater", "formline", "signal-room", "privacy")
BUILD_PACKAGES = ("build-essential", "libssl-dev", "zlib1g-dev", "ca-certificates", "curl", "iproute2")
CADDY_APT = "https://dl.cloudsmith.io/public/caddy/stable"
CADDY_IMPORT = f"import {CONFIG}/Caddyfile"
HTTP = build_opener(ProxyHandler({}))
TERMINAL_COLORS = {"info": "36", "ready": "32", "wait": "33", "error": "31"}


def status_line(label, message, tone="info", stream=None):
    stream = sys.stdout if stream is None else stream
    heading = f"[{label}]"
    if stream.isatty() and "NO_COLOR" not in os.environ and os.environ.get("TERM") != "dumb":
        heading = f"\033[1;{TERMINAL_COLORS[tone]}m{heading}\033[0m"
    print(f"  {heading} {message}", file=stream, flush=True)


def run(*command, quiet=False):
    if not quiet:
        subprocess.run(command, check=True)
        return
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False)
    if result.returncode:
        print(result.stdout, file=sys.stderr, end="")
        result.check_returncode()


def systemctl(*arguments):
    run("systemctl", *arguments)


def quiet_systemctl(*arguments):
    subprocess.run(("systemctl", *arguments), check=False)


def atomic_write(path, data, mode=0o644, owner=None):
    if isinstance(data, str):
        data = data.encode()
    fd, temporary = tempfile.mkstemp(prefix=".mtproxy-web-", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            if owner:
                os.fchown(stream.fileno(), *owner)
            os.fchmod(stream.fileno(), mode)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        with contextlib.suppress(FileNotFoundError):
            os.unlink(temporary)


def write_json(path, value, mode=0o644):
    atomic_write(path, json.dumps(value, indent=2) + "\n", mode)


def read_json(path):
    return json.loads(path.read_text())


def valid_hostname(value):
    labels = value.split(".")
    if len(value) > 253 or len(labels) < 2 or labels[-1].isdigit() or any(
        not re.fullmatch(r"[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?", label)
        for label in labels
    ):
        raise argparse.ArgumentTypeError("Use a lowercase DNS hostname with no scheme, port or path.")
    return value


def valid_port(value):
    if not value.isascii() or not value.isdecimal() or not 1024 <= int(value) <= 65535:
        raise argparse.ArgumentTypeError("Use a port between 1024 and 65535.")
    return int(value)


def valid_nat(value):
    try:
        local, public = value.split(":")
        return f"{ipaddress.IPv4Address(local)}:{ipaddress.IPv4Address(public)}"
    except ValueError as exc:
        raise argparse.ArgumentTypeError("NAT format is local-IPv4:public-IPv4.") from exc


def valid_public_ipv4(value):
    try:
        address = ipaddress.IPv4Address(value)
        if address.is_global and not address.is_multicast:
            return address
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("Supply a public IPv4 address for this server.")


def valid_http_ipv4(value):
    try:
        address = ipaddress.IPv4Address(value)
        if not address.is_unspecified and not address.is_multicast and int(address) != 0xffffffff:
            return str(address)
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("Supply the public or LAN IPv4 address used to reach this server.")


def valid_wait(value):
    if value.isascii() and value.isdecimal() and len(value) <= 3 and 1 <= int(value) <= 600:
        return int(value)
    raise argparse.ArgumentTypeError("HTTPS wait must be between 1 and 600 seconds.")


def valid_proxy_tag(value):
    if re.fullmatch(r"[0-9a-fA-F]{32}", value):
        return value.lower()
    raise argparse.ArgumentTypeError("The @MTProxybot tag must contain exactly 32 hexadecimal characters.")


def valid_upstream(value):
    try:
        url = urlsplit(value)
        if url.scheme == "http" and url.netloc == f"127.0.0.1:{url.port}" and (
            url.port and url.path in ("", "/") and not url.query and not url.fragment
        ):
            return f"http://127.0.0.1:{url.port}"
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("Use a local origin such as http://127.0.0.1:3000.")


def check_ports(ports, host="127.0.0.1"):
    if len(set(ports)) != len(ports):
        raise ValueError("The three private ports must be different.")
    for port in ports:
        with socket.socket() as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                listener.bind((host, port))
            except OSError as exc:
                raise ValueError(f"Local port {port} is already in use.") from exc


def choose_stats_port(requested, reserved, current=None):
    if current and requested in (None, current):
        return current
    candidates = (requested,) if requested else (8888, 18888)
    for port in candidates:
        if port in reserved:
            continue
        try:
            check_ports((port,))
            return port
        except ValueError:
            if requested:
                raise
    raise ValueError("No available stats port. Specify an unused port with --stats-port.")


def backend_environment():
    return dict(line.split("=", 1) for line in (CONFIG / "backend.env").read_text().splitlines() if "=" in line)


def write_backend_environment(settings, mode=0o644):
    atomic_write(CONFIG / "backend.env", "".join(f"{key}={value}\n" for key, value in settings.items()), mode)


def package_programs():
    programs = {name: SOURCE / "build" / name for name in BINARIES}
    if any(not path.is_file() for path in programs.values()):
        raise ValueError("Build both programs with ./webproxy/build.sh first.")
    return programs | {name: SOURCE / name for name in SCRIPTS}


def unit_sources():
    paths = {name: SOURCE / "systemd" / name for name in UNITS}
    missing = [str(path) for path in paths.values() if not path.is_file()]
    if missing:
        raise ValueError("Project checkout is missing systemd files: " + ", ".join(missing))
    return paths


def copy_public_site(source, dest):
    source = source.resolve(strict=True)
    if dest.is_relative_to(source):
        raise ValueError("The public website cannot contain its own installation directory.")
    if not (source / "index.html").is_file():
        raise ValueError("The public website must contain index.html at its root.")
    for path in source.rglob("*"):
        relative = path.relative_to(source)
        if any(part.startswith(".") for part in relative.parts):
            continue
        if path.is_symlink() or not (path.is_dir() or path.is_file()):
            raise ValueError(f"Public site includes a symlink or a special file: {relative}")
        if path.is_file():
            target = dest / relative
            target.parent.mkdir(parents=True, exist_ok=True, mode=0o755)
            shutil.copyfile(path, target)
            target.chmod(0o644)

def public_index(settings):
    root = settings.get("public_dir")
    return Path(root) / "index.html" if root else None


def download_telegram_config():
    data = {}
    with tempfile.TemporaryDirectory(prefix="mtproxy-web-routes-") as directory:
        for name, url in TELEGRAM_FILES.items():
            dest = Path(directory) / name
            run(
                "curl", "--fail", "--silent", "--show-error", "--location", "--retry", "2",
                "--connect-timeout", "8", "--max-time", "25", "--max-filesize", "1048576",
                "--proto", "=https", "--proto-redir", "=https", "--output", str(dest), url,
            )
            data[name] = dest.read_bytes()
    return data


def validate_telegram_config(binary, data):
    with tempfile.TemporaryDirectory(prefix="mtproxy-web-validate-") as directory:
        path = Path(directory)
        for name, content in data.items():
            atomic_write(path / name, content, 0o400)
        subprocess.run(
            (str(binary), "--check-config", "--aes-pwd", str(path / "proxy-secret"),
             str(path / "proxy-multi.conf")), check=True, timeout=10,
        )


def write_telegram_config(data):
    for name, content in data.items():
        atomic_write(CONFIG / "telegram" / name, content, 0o400)


def profile(port, carrier, secret, stats_port):
    return {"profiles": [{
        "name": "default",
        "secret": secret,
        "backend": f"127.0.0.1:{port}",
        "backend_stats": f"127.0.0.1:{stats_port}",
        "carrier_mode": carrier,
    }]}


def caddy_site(domain, relay_port):
    return f"""{domain} {{
    encode zstd gzip
    header {{
        -Via
        Strict-Transport-Security "max-age=31536000"
    }}
    reverse_proxy 127.0.0.1:{relay_port} {{
        transport http {{
            response_header_timeout 40s
        }}
    }}
}}
"""


def relay_check_config():
    settings = read_json(CONFIG / "relay.json")
    settings["token_key_file"] = str(CONFIG / "token.key")
    with tempfile.TemporaryDirectory(prefix="mtproxy-web-check-") as temporary:
        candidate = Path(temporary) / "relay.json"
        write_json(candidate, settings, 0o600)
        run(
            str(APP / "bin/tproxy-server"), "-check", "-config", str(candidate),
            "-profiles-file", str(CONFIG / "profiles.json"),
        )


def relay_ready(timeout=20):
    config = read_json(CONFIG / "relay.json")
    environment = backend_environment()
    backend_port = int(environment["WEB_BACKEND_PORT"])
    address = f"http://{config['admin_listen']}/readyz"
    stats_port = environment.get("WEB_STATS_PORT")
    proxy_tag = environment.get("WEB_PROXY_TAG")
    if not stats_port:
        raise RuntimeError("The WEB backend has no stats port for upstream readiness. Run upgrade.")
    deadline = time.monotonic() + timeout
    while True:
        try:
            with socket.create_connection(("127.0.0.1", backend_port), timeout=1):
                pass
            with HTTP.open(address, timeout=1) as response:
                ready = response.status == 200
            if ready:
                with HTTP.open(f"http://127.0.0.1:{stats_port}/stats", timeout=1) as response:
                    report = dict(line.split(b"\t", 1) for line in response.read(65536).splitlines()
                                  if b"\t" in line)
                    ready = response.status == 200 and b"total_connections" in report
                    for metric in (b"total_ready_targets", b"total_ready_outbound_connections"):
                        value = report.get(metric, b"")
                        ready = ready and value.isdigit() and int(value) > 0
                    if ready and proxy_tag is not None:
                        ready = report.get(b"proxy_tag_set") == (b"1" if proxy_tag else b"0")
            if ready:
                return
        except OSError:
            pass
        if time.monotonic() >= deadline:
            raise RuntimeError("The WEB relay, MTProxy backend, or upstream RPC connections did not become ready.")
        time.sleep(0.25)


def show_link(include_https=False):
    domain = read_json(CONFIG / "relay.json")["public_hostname"]
    proxy_secret = (CONFIG / "client-secret").read_text().strip()
    query = urlencode({"server": domain, "secret": proxy_secret})
    print("tg://webproxy?" + query)
    if include_https:
        print("https://t.me/webproxy?" + query)


def reload_caddy(caddy, path, admin):
    command = [caddy, "reload", "--config", str(path), "--adapter", "caddyfile"]
    if admin:
        command.extend(("--address", admin))
    run(*command, quiet=True)


def caddy_version(caddy):
    raw = subprocess.check_output((caddy, "version"), text=True)
    found = re.search(r"\bv?(\d+)\.(\d+)\.(\d+)\b", raw)
    return tuple(map(int, found.groups())) if found else (0, 0, 0)


def update_packaged_caddy(caddy):
    if Path(caddy).resolve() != Path("/usr/bin/caddy").resolve() or missing_packages(("caddy",)):
        raise ValueError("Update the active custom Caddy installation to 2.11 or newer, then rerun stats enable.")
    status_line("CADDY", "Checking for a newer signed Caddy package")
    if Path("/etc/apt/sources.list.d/caddy-stable.list").exists():
        apt("update")
    else:
        add_caddy_repository()
    apt("install", "-y", "-o", "Dpkg::Options::=--force-confdef", "-o", "Dpkg::Options::=--force-confold",
        "--only-upgrade", "caddy")
    return caddy_version(caddy)


def dashboard_caddy(fragment, relay_port, dashboard_port, public_ip, version):
    fragment = re.sub(r"(?ms)^    # BEGIN MTProxy dashboard\n.*?^    # END MTProxy dashboard\n", "", fragment)
    fragment = re.sub(r"(?ms)^# BEGIN MTProxy dashboard IP\n.*?^# END MTProxy dashboard IP\n?", "", fragment)
    anchor = f"    reverse_proxy 127.0.0.1:{relay_port} {{\n"
    if fragment.count(anchor) != 1 or "# BEGIN MTProxy dashboard" in fragment:
        raise ValueError("The WEB Caddyfile fragment must have one matching relay reverse_proxy block.")
    skip = "log_skip" if version >= (2, 8, 0) else "skip_log"
    route = ("    @mtproxy_stats path /stats /stats/*\n"
             f"    {skip} @mtproxy_stats\n"
             "    handle @mtproxy_stats {\n"
             f"        reverse_proxy 127.0.0.1:{dashboard_port}\n"
             "    }\n")
    fragment = fragment.replace(anchor, "    # BEGIN MTProxy dashboard\n" + route +
                                "    # END MTProxy dashboard\n" + anchor, 1)
    if public_ip:
        fragment = fragment.rstrip() + (
            "\n# BEGIN MTProxy dashboard IP\n"
            f"https://{public_ip} {{\n"
            "    tls {\n"
            "        issuer acme https://acme-v02.api.letsencrypt.org/directory {\n"
            "            profile shortlived\n"
            "            disable_tlsalpn_challenge\n"
            "        }\n"
            "    }\n" + route +
            "    handle {\n"
            "        respond 404\n"
            "    }\n"
            "}\n# END MTProxy dashboard IP\n"
        )
    return fragment


def dashboard_key(path, rotate=False):
    key = secrets.token_urlsafe(32) if rotate or not path.exists() else path.read_text().strip()
    if not re.fullmatch(r"[A-Za-z0-9_-]{43}", key):
        raise ValueError("The dashboard key is invalid. Rerun the enable command with --rotate.")
    return key


def show_dashboard(_args=None, *, directories=None):
    links = []
    for directory in directories or (HTTP_CONFIG, CONFIG):
        settings_path = directory / "dashboard.json"
        if not settings_path.is_file():
            continue
        try:
            key = (directory / "dashboard.key").read_text().strip()
        except PermissionError:
            status_line("STATS", "Run stats link with sudo to view the dashboard links.")
            return
        if not re.fullmatch(r"[A-Za-z0-9_-]{43}", key):
            raise ValueError("The dashboard key is invalid. Rerun the enable command with --rotate.")
        settings = read_json(settings_path)
        if directory == HTTP_CONFIG:
            links.append(f"http://{settings['ip']}:{settings['listen_port']}/stats/{key}/")
        else:
            links.append(f"https://{settings['domain']}/stats/{key}/")
            if settings.get("ip"):
                links.append(f"https://{settings['ip']}/stats/{key}/")
    if not links:
        status_line("STATS", "Run stats enable to publish the dashboard.")
        return
    status_line("STATS", "Dashboard links · keep these links private")
    for link in links:
        print(link)


def dashboard_assets(app, unit):
    build = SOURCE / "build"
    build.mkdir(exist_ok=True)
    with (build / ".lock").open("a", encoding="utf-8") as lockfile:
        fcntl.flock(lockfile, fcntl.LOCK_EX)
        run("make", "-C", str(SOURCE / "relay"), "stats", quiet=True)
        binary = (build / STATS_BINARY).read_bytes()
    files = {app / "bin" / STATS_BINARY: binary,
             UNIT_DIR / unit: (SOURCE / "systemd" / unit).read_bytes()}
    for name in ("index.html", "dashboard.css", "dashboard.js"):
        files[app / "stats" / name] = (SOURCE / "stats" / name).read_bytes()
    return files


@contextlib.contextmanager
def update_dashboard_files(files, key_path):
    backups = {}
    for path in files:
        if path.exists():
            info = path.stat()
            backups[path] = (path.read_bytes(), stat.S_IMODE(info.st_mode), (info.st_uid, info.st_gid))
    try:
        for path, data in files.items():
            _, old_mode, owner = backups.get(path, (None, 0o644, None))
            mode = 0o400 if path == key_path else old_mode
            if path.name == STATS_BINARY:
                mode = 0o755
            atomic_write(path, data, mode, owner)
        yield
    except BaseException:
        for path in files:
            if path in backups:
                atomic_write(path, *backups[path])
            else:
                path.unlink(missing_ok=True)
        raise


def dashboard_ready(port, key, unit=DASHBOARD):
    address = f"http://127.0.0.1:{port}/stats/{key}/"
    deadline = time.monotonic() + 8
    while True:
        try:
            with HTTP.open(address, timeout=.5) as response:
                page_ready = response.geturl() == address and response.status == 200 and b"<title>" in response.read(2048)
            if page_ready:
                with HTTP.open(address + "data.json", timeout=3) as response:
                    data = json.load(response)
                    sources = data.get("sources") if isinstance(data, dict) else None
                    if isinstance(sources, dict) and {"native", "web", "relay"} <= sources.keys():
                        return
        except (OSError, ValueError, HTTPException):
            pass
        if time.monotonic() >= deadline:
            raise RuntimeError(f"The dashboard did not respond. See journalctl -u {unit}.")
        time.sleep(.15)


def enable_dashboard(args):
    relay_path = CONFIG / "relay.json"
    if not relay_path.is_file():
        enable_http_dashboard(args)
        return
    relay_settings = read_json(relay_path)
    caddy = shutil.which("caddy")
    if not caddy:
        raise ValueError("Install Caddy or add its executable to the command path.")
    live = args.caddyfile.resolve(strict=True)
    if CADDY_IMPORT.encode() not in live.read_bytes():
        raise ValueError("The active Caddyfile must import the WEB Proxy fragment. Check --caddyfile.")

    version = caddy_version(caddy)
    settings_path = CONFIG / "dashboard.json"
    key_path = CONFIG / "dashboard.key"
    previous = read_json(settings_path) if settings_path.is_file() else {}
    public_ip = str(args.ip) if args.ip else previous.get("ip")
    if public_ip:
        public_ip = str(valid_public_ipv4(public_ip))
        if version < (2, 11, 0) and args.update_caddy:
            version = update_packaged_caddy(caddy)
        if version < (2, 11, 0):
            if previous.get("ip"):
                raise ValueError("The existing IP route requires Caddy 2.11 or newer.")
            public_ip = None
            status_line("IP", "Caddy 2.11 or newer is required for public IP TLS. Enabling the domain URL.", "wait")
    port = previous.get("listen_port", 18182)
    if not previous:
        check_ports((port,))
    native_port = args.native_port if args.native_port is not None else previous.get("native_port", 8888)
    web_port = int(backend_environment().get("WEB_STATS_PORT") or 0) or None
    if native_port == web_port:
        status_line("NATIVE", "That port belongs to the WEB backend. Set --native-port to the native process's -p port.", "wait")
    relay_port = int(relay_settings["listen"].rsplit(":", 1)[1])
    admin_port = int(relay_settings["admin_listen"].rsplit(":", 1)[1])
    key = dashboard_key(key_path, args.rotate)
    settings = {"domain": relay_settings["public_hostname"], "ip": public_ip, "listen_port": port,
                "native_port": native_port, "web_port": web_port, "relay_port": admin_port}
    fragment_path = CONFIG / "Caddyfile"
    files = dashboard_assets(APP, DASHBOARD) | {
        settings_path: json.dumps(settings, indent=2) + "\n",
        key_path: key + "\n",
        fragment_path: dashboard_caddy(fragment_path.read_text(), relay_port, port, public_ip, version),
    }
    was_running = subprocess.run(("systemctl", "is-active", "--quiet", DASHBOARD), check=False).returncode == 0
    (APP / "stats").mkdir(mode=0o755, exist_ok=True)
    reload_attempted = False
    status_line("STATS", "Installing the local stats service and validating Caddy")
    try:
        with update_dashboard_files(files, key_path):
            run(caddy, "validate", "--config", str(live), "--adapter", "caddyfile", quiet=True)
            systemctl("daemon-reload")
            systemctl("restart", DASHBOARD)
            dashboard_ready(port, key, DASHBOARD)
            reload_attempted = True
            reload_caddy(caddy, live, args.caddy_admin)
            systemctl("enable", "--quiet", DASHBOARD)
    except BaseException:
        quiet_systemctl("daemon-reload")
        if was_running:
            quiet_systemctl("restart", DASHBOARD)
        else:
            quiet_systemctl("disable", "--now", DASHBOARD)
        if reload_attempted:
            with contextlib.suppress(OSError, subprocess.SubprocessError):
                reload_caddy(caddy, live, args.caddy_admin)
        raise
    status_line("STATS", "Dashboard enabled", "ready")
    if public_ip:
        status_line("IP", "The direct IP link will work once Caddy obtains its certificate.", "wait")
    show_dashboard(directories=(CONFIG,))


def enable_http_dashboard(args):
    settings_path = HTTP_CONFIG / "dashboard.json"
    key_path = HTTP_CONFIG / "dashboard.key"
    previous = read_json(settings_path) if settings_path.is_file() else {}
    current_port = previous.get("listen_port")
    requested_port = getattr(args, "port", None)
    port = requested_port if requested_port is not None else previous.get("listen_port", 8080)
    native_port = args.native_port if args.native_port is not None else previous.get("native_port", 8888)
    if port == native_port:
        raise ValueError("The HTTP dashboard port and the native proxy stats port must be different.")
    was_running = subprocess.run(("systemctl", "is-active", "--quiet", HTTP_DASHBOARD), check=False).returncode == 0
    if port != current_port or not was_running:
        check_ports((port,), host="0.0.0.0")
    key = dashboard_key(key_path, args.rotate)
    address = str(args.ip) if args.ip is not None else detect_dashboard_ipv4(previous.get("ip"))
    settings = {"ip": address, "listen_port": port, "native_port": native_port, "standalone_http": True}
    files = dashboard_assets(HTTP_APP, HTTP_DASHBOARD) | {
        settings_path: json.dumps(settings, indent=2) + "\n",
        key_path: key + "\n",
    }
    HTTP_CONFIG.mkdir(mode=0o755, exist_ok=True)
    for name in ("bin", "stats"):
        (HTTP_APP / name).mkdir(mode=0o755, parents=True, exist_ok=True)

    was_enabled = subprocess.run(("systemctl", "is-enabled", "--quiet", HTTP_DASHBOARD),
                                 check=False, stderr=subprocess.DEVNULL).returncode == 0
    status_line("STATS", "Installing the standalone HTTP dashboard")
    restarting = enabling = False
    try:
        with update_dashboard_files(files, key_path):
            systemctl("daemon-reload")
            restarting = True
            systemctl("restart", HTTP_DASHBOARD)
            dashboard_ready(port, key, HTTP_DASHBOARD)
            enabling = True
            systemctl("enable", "--quiet", HTTP_DASHBOARD)
    except BaseException:
        if enabling and not was_enabled:
            quiet_systemctl("disable", "--quiet", HTTP_DASHBOARD)
        if restarting:
            quiet_systemctl("stop", HTTP_DASHBOARD)
        quiet_systemctl("daemon-reload")
        if restarting and was_running:
            quiet_systemctl("start", HTTP_DASHBOARD)
        raise
    status_line("STATS", "Standalone HTTP dashboard enabled", "ready")
    show_dashboard(directories=(HTTP_CONFIG,))


def command_output(*command):
    return subprocess.check_output(command, text=True).strip()


def check_public_ports():
    service = subprocess.run(("systemctl", "show", "caddy.service", "-p", "MainPID", "--value"),
                             capture_output=True, text=True, check=False)
    pid = service.stdout.strip()
    listeners = command_output("ss", "-H", "-ltnp", "( sport = :80 or sport = :443 )")
    for line in listeners.splitlines():
        owners = set(re.findall(r"\bpid=(\d+)", line))
        if pid and pid != "0" and owners == {pid}:
            continue
        raise ValueError(
            f"Caddy needs TCP 80 and 443 on its public address. Existing listener: {line.strip()}. "
            "If native MTProxy uses -H 443, move it to another port and update its links, "
            "or deploy WEB on a separate server. The installer leaves existing listeners running."
        )


def apt(*arguments):
    subprocess.run(("apt-get", *arguments), check=True, env={**os.environ, "DEBIAN_FRONTEND": "noninteractive"})


def missing_packages(packages):
    missing = []
    for package in packages:
        status = subprocess.run(("dpkg-query", "-W", "-f=${db:Status-Status}", package),
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, check=False)
        if status.returncode or status.stdout != "installed":
            missing.append(package)
    return missing


def add_caddy_repository():
    list_path = Path("/etc/apt/sources.list.d/caddy-stable.list")
    key_path = Path("/usr/share/keyrings/caddy-stable-archive-keyring.gpg")
    if list_path.exists():
        raise ValueError(f"APT has no Caddy candidate. Check the existing source {list_path} and run apt-get update.")
    apt("install", "-y", "gnupg", "debian-keyring", "debian-archive-keyring")
    with tempfile.TemporaryDirectory(prefix="mtproxy-web-caddy-") as temporary:
        key = Path(temporary) / "caddy.asc"
        binary = key.with_suffix(".gpg")
        run("curl", "-fsSL", "--retry", "2", "--max-time", "60", "--proto", "=https",
            "--proto-redir", "=https", "-o", str(key), f"{CADDY_APT}/gpg.key")
        run("gpg", "--batch", "--dearmor", "--output", str(binary), str(key))
        if key_path.exists() and key_path.read_bytes() != binary.read_bytes():
            raise ValueError(f"Check the existing Caddy signing key at {key_path}.")
        if not key_path.exists():
            atomic_write(key_path, binary.read_bytes())
    atomic_write(list_path, f"deb [signed-by={key_path}] {CADDY_APT}/deb/debian any-version main\n")
    apt("update")


def prepare(_args):
    status_line("SETUP", "Checking Caddy, TCP ports, and build dependencies")
    unit_sources()
    if platform.machine() != "x86_64" or not Path("/run/systemd/system").is_dir() or not shutil.which("apt-get"):
        raise ValueError("Run on an x86-64 Ubuntu or Debian server with systemd and APT.")
    if shutil.which("ss"):
        check_public_ports()
    dependencies = missing_packages(BUILD_PACKAGES)
    need_caddy = not shutil.which("caddy")
    if dependencies or need_caddy:
        apt("update")
    if dependencies:
        apt("install", "-y", *dependencies)
    check_public_ports()
    if need_caddy:
        candidate = subprocess.run(("apt-cache", "show", "caddy"), capture_output=True, text=True, check=False)
        if not re.search(r"(?m)^Version: ", candidate.stdout):
            add_caddy_repository()
        apt("install", "-y", "caddy")
    caddy = shutil.which("caddy")
    if not caddy or not DEFAULT_CADDYFILE.is_file():
        raise ValueError(f"The standard Caddy service requires a Caddy executable and {DEFAULT_CADDYFILE}.")
    run(caddy, "validate", "--config", str(DEFAULT_CADDYFILE), "--adapter", "caddyfile", quiet=True)
    check_public_ports()
    systemctl("start", "caddy.service")
    run("bash", str(SOURCE / "build.sh"))


def route_ipv4():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.connect(("1.1.1.1", 53))
        return ipaddress.IPv4Address(probe.getsockname()[0])


def public_egress_ipv4():
    with HTTP.open("https://api.ipify.org", timeout=6) as response:
        return valid_public_ipv4(response.read(64).decode("ascii").strip())


def detect_dashboard_ipv4(previous=None):
    try:
        local = route_ipv4()
        if local.is_global:
            return str(local)
    except OSError:
        local = ipaddress.IPv4Address("127.0.0.1")
    try:
        return str(public_egress_ipv4())
    except (OSError, UnicodeError, HTTPException, argparse.ArgumentTypeError):
        address = previous or str(local)
        status_line("IP", f"Public IPv4 detection unavailable. Using {address}.", "wait")
        return address


def resolve_nat(args):
    try:
        records = {ipaddress.IPv4Address(item[4][0]) for item in
                   socket.getaddrinfo(args.domain, 443, socket.AF_INET, socket.SOCK_STREAM)}
    except socket.gaierror as exc:
        raise ValueError(f"Create a DNS A record for {args.domain} pointing to this server and retry.") from exc
    if args.nat_info:
        try:
            public = valid_public_ipv4(args.nat_info.split(":")[1])
        except argparse.ArgumentTypeError as exc:
            raise ValueError(str(exc)) from exc
        mapping = args.nat_info
    else:
        local = route_ipv4()
        public = args.public_ip or local
        if not args.public_ip and not local.is_global:
            try:
                public = public_egress_ipv4()
            except (OSError, UnicodeError, HTTPException, argparse.ArgumentTypeError) as exc:
                raise ValueError("Could not detect the public IPv4. Supply --public-ip PUBLIC_IPV4.") from exc
        mapping = f"{local}:{public}" if local != public else None
    if records != {public}:
        addresses = ", ".join(str(address) for address in sorted(records))
        raise ValueError(f"DNS A for {args.domain} resolves to {addresses or 'no IPv4 address'}. "
                         f"It must point directly to {public}. Use --public-ip if the origin differs from the detected IP.")
    status_line("DNS", f"{args.domain} resolves to {public}", "ready")
    return mapping


def start_with_proxy_tag(tag):
    env_path = CONFIG / "backend.env"
    previous_env = env_path.read_bytes()
    env_mode = stat.S_IMODE(env_path.stat().st_mode)
    environment = backend_environment()
    env_changed = environment.get("WEB_PROXY_TAG") != tag
    environment["WEB_PROXY_TAG"] = tag

    launcher = APP / "bin/run-backend.sh"
    previous_launcher = launcher.read_bytes()
    launcher_mode = stat.S_IMODE(launcher.stat().st_mode)
    source_launcher = (SOURCE / "run-backend.sh").read_bytes()
    launcher_changed = previous_launcher != source_launcher

    was_running = subprocess.run(("systemctl", "is-active", "--quiet", BACKEND), check=False).returncode == 0
    restarting = False
    try:
        if launcher_changed:
            atomic_write(launcher, source_launcher, launcher_mode)
        if env_changed:
            write_backend_environment(environment, env_mode)
        restarting = True
        systemctl("restart", BACKEND)
        systemctl("start", "caddy.service", RELAY, TIMER)
        relay_ready()
    except BaseException:
        if launcher_changed:
            atomic_write(launcher, previous_launcher, launcher_mode)
        if env_changed:
            atomic_write(env_path, previous_env, env_mode)
        if restarting:
            quiet_systemctl("restart" if was_running else "stop", BACKEND)
        raise


def serve_existing(args):
    settings = read_json(CONFIG / "relay.json")
    if settings["public_hostname"] != args.domain:
        raise ValueError(f"WEB Proxy is installed for {settings['public_hostname']}. Use that hostname on this server.")
    if args.theme:
        current = public_index(settings)
        requested = SOURCE / "sites" / args.theme / "index.html"
        if not current or not current.is_file() or current.read_bytes() != requested.read_bytes():
            raise ValueError("Use upgrade --theme NAME to change the theme on an existing installation.")
    if args.carrier and args.carrier != read_json(CONFIG / "profiles.json")["profiles"][0]["carrier_mode"]:
        raise ValueError("Use webproxyctl.py carrier MODE to change the carrier on an existing installation.")
    if (args.nat_info or args.public_ip) and (resolve_nat(args) or "") != backend_environment().get("WEB_NAT_INFO", ""):
        raise ValueError("The supplied IP mapping differs from the active WEB backend configuration.")
    check_public_ports()
    if args.proxy_tag:
        start_with_proxy_tag(args.proxy_tag)
    else:
        systemctl("start", "caddy.service", BACKEND, RELAY, TIMER)
        relay_ready()


def wait_for_https(domain, timeout):
    index = public_index(read_json(CONFIG / "relay.json"))
    expected = index.read_bytes() if index else None
    deadline = time.monotonic() + timeout
    while True:
        remaining = max(0.1, deadline - time.monotonic())
        try:
            with HTTP.open(f"https://{domain}/", timeout=min(remaining, 6)) as response:
                result = urlsplit(response.geturl())
                if result.scheme != "https" or result.hostname != domain or response.status != 200:
                    raise ValueError(f"unexpected website response at {response.geturl()}")
                if expected is not None and response.read(len(expected) + 1) != expected:
                    raise ValueError("HTTPS reached a different website than the installed template")
                return
        except (OSError, ValueError) as error:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise RuntimeError(f"Local WEB services are up, but HTTPS on {domain} is not ready ({error}). "
                                   "Check DNS, inbound TCP 80/443 and `journalctl -u caddy -n 40`, then rerun start.") from error
            time.sleep(min(2, remaining))


def start(args):
    if (CONFIG / "relay.json").is_file():
        serve_existing(args)
    else:
        if any(path.exists() or path.is_symlink() for path in (CONFIG, APP, *(UNIT_DIR / unit for unit in UNITS))):
            raise ValueError("An incomplete WEB installation exists under /etc, /opt or /etc/systemd/system. Inspect it before retrying.")
        if shutil.which("ss"):
            check_public_ports()
        mapping = resolve_nat(args)
        theme = args.theme or secrets.choice(THEMES)
        website = SOURCE / "sites" / theme
        if not (website / "index.html").is_file():
            raise ValueError(f"The checkout is missing the bundled template at {website}.")
        prepare(args)
        install(argparse.Namespace(domain=args.domain, site_dir=website, site_upstream=None,
                                   caddyfile=DEFAULT_CADDYFILE, caddy_admin=None,
                                   ports=(18180, 18181, 12398), stats_port=None,
                                   nat_info=mapping, carrier=args.carrier or "https",
                                   proxy_tag=args.proxy_tag, quiet=True))
        status_line("SITE", f"Published {theme}", "ready")
    status_line("TLS", f"Waiting for https://{args.domain}/", "wait")
    wait_for_https(args.domain, args.https_wait)
    status_line("READY", f"WEB proxy at https://{args.domain}/", "ready")
    status_line("TELEGRAM", "Connection links")
    show_link(include_https=True)
    if (CONFIG / "dashboard.json").is_file():
        show_dashboard()


def install(args):
    units = unit_sources()
    if args.site_dir and not (args.site_dir / "index.html").is_file():
        raise ValueError(f"Create {args.site_dir / 'index.html'} or use the bundled site with start.")
    caddy = shutil.which("caddy")
    if not caddy:
        raise ValueError("Install Caddy or add its executable to the command path.")
    subprocess.run(("systemctl", "show", "--property=Version", "--value"), check=True,
                   stdout=subprocess.DEVNULL)
    live_caddyfile = args.caddyfile.resolve(strict=True)
    original = live_caddyfile.read_bytes()
    original_metadata = live_caddyfile.stat()
    mode = stat.S_IMODE(original_metadata.st_mode)
    owner = (original_metadata.st_uid, original_metadata.st_gid)
    unit_paths = [UNIT_DIR / unit for unit in UNITS]
    if any(path.exists() or path.is_symlink() for path in [CONFIG, APP, *unit_paths]):
        raise ValueError("WEB Proxy files already exist. Use upgrade for an existing installation.")
    if CADDY_IMPORT.encode() in original:
        raise ValueError("The Caddyfile already references the WEB Proxy fragment.")
    programs = package_programs()
    site_port = urlsplit(args.site_upstream).port if args.site_upstream else None
    if site_port in args.ports:
        raise ValueError("The public website upstream and WEB Proxy must use different ports.")
    check_ports(args.ports)
    stats_port = choose_stats_port(args.stats_port, (*args.ports, site_port))
    telegram_data = download_telegram_config()
    validate_telegram_config(programs["mtproto-proxy"], telegram_data)

    relay_port, admin_port, backend_port = args.ports
    updated = original + (b"" if original.endswith(b"\n") else b"\n") + (
        f"\n{CADDY_IMPORT}\n".encode()
    )
    proxy_secret = secrets.token_hex(16)
    caddy_changed = False
    services_started = False
    try:
        CONFIG.mkdir(mode=0o755)
        (CONFIG / "telegram").mkdir(mode=0o700)
        (APP / "bin").mkdir(parents=True, mode=0o755)
        for name, program in programs.items():
            atomic_write(APP / "bin" / name, program.read_bytes(), 0o755)

        config = {
            "public_hostname": args.domain,
            "listen": f"127.0.0.1:{relay_port}",
            "admin_listen": f"127.0.0.1:{admin_port}",
            "token_key_file": f"/run/credentials/{RELAY}/token.key",
            "profiles_file": f"/run/credentials/{RELAY}/profiles.json",
        }
        if args.site_dir:
            copy_public_site(args.site_dir, APP / "site")
            config["public_dir"] = str(APP / "site")
        else:
            config["public_upstream"] = args.site_upstream

        write_json(CONFIG / "relay.json", config)
        write_json(CONFIG / "profiles.json", profile(backend_port, args.carrier, proxy_secret, stats_port), 0o400)
        atomic_write(CONFIG / "client-secret", proxy_secret + "\n", 0o400)
        atomic_write(CONFIG / "token.key", secrets.token_bytes(32), 0o400)
        write_backend_environment({
            "WEB_BACKEND_PORT": backend_port, "WEB_STATS_PORT": stats_port, "WEB_NAT_INFO": args.nat_info or "",
            "WEB_PROXY_TAG": args.proxy_tag or "",
        })
        write_telegram_config(telegram_data)
        atomic_write(CONFIG / "Caddyfile", caddy_site(args.domain, relay_port))
        atomic_write(CONFIG / "Caddyfile.before", original, 0o600)
        for unit in unit_paths:
            atomic_write(unit, units[unit.name].read_bytes())
        relay_check_config()

        fd, candidate = tempfile.mkstemp(prefix=".mtproxy-web-validate-", dir=live_caddyfile.parent)
        try:
            with os.fdopen(fd, "wb") as stream:
                stream.write(updated)
            run(caddy, "validate", "--config", candidate, "--adapter", "caddyfile", quiet=True)
        finally:
            os.unlink(candidate)

        systemctl("daemon-reload")
        services_started = True
        systemctl("start", BACKEND, RELAY)
        relay_ready()
        if live_caddyfile.read_bytes() != original:
            raise RuntimeError("The Caddyfile changed during installation.")
        atomic_write(live_caddyfile, updated, mode, owner)
        caddy_changed = True
        reload_caddy(caddy, live_caddyfile, args.caddy_admin)
        systemctl("enable", "--quiet", BACKEND, RELAY)
        systemctl("enable", "--quiet", "--now", TIMER)
    except BaseException:
        if caddy_changed:
            live = live_caddyfile.read_bytes()
            if live == updated:
                atomic_write(live_caddyfile, original, mode, owner)
            elif (CADDY_IMPORT + "\n").encode() in live:
                atomic_write(live_caddyfile, live.replace((CADDY_IMPORT + "\n").encode(), b"", 1), mode, owner)
            with contextlib.suppress(OSError, subprocess.SubprocessError):
                reload_caddy(caddy, live_caddyfile, args.caddy_admin)
        if services_started:
            quiet_systemctl("disable", "--now", TIMER, RELAY, BACKEND)
        for unit in unit_paths:
            unit.unlink(missing_ok=True)
        for directory in (CONFIG, APP):
            if directory.is_dir():
                shutil.rmtree(directory)
        quiet_systemctl("daemon-reload")
        raise

    if not getattr(args, "quiet", False):
        status_line("WEB", f"Installed for {args.domain}", "ready")
        status_line("TLS", "Caddy manages the public certificate", "wait")
        status_line("TELEGRAM", "Connection link")
        show_link()


def upgrade(args):
    programs = package_programs()
    config_path = CONFIG / "relay.json"
    settings = read_json(config_path)
    env_path = CONFIG / "backend.env"
    env = backend_environment()
    reserved = (int(settings["listen"].rsplit(":", 1)[1]),
                int(settings["admin_listen"].rsplit(":", 1)[1]), int(env["WEB_BACKEND_PORT"]))
    current = int(env["WEB_STATS_PORT"]) if env.get("WEB_STATS_PORT") else None
    stats_port = choose_stats_port(args.stats_port, reserved, current)
    profiles_path = CONFIG / "profiles.json"
    old_profiles = profiles_path.read_bytes()
    profiles = json.loads(old_profiles)
    for entry in profiles["profiles"]:
        if entry["backend"] == f"127.0.0.1:{env['WEB_BACKEND_PORT']}":
            entry["backend_stats"] = f"127.0.0.1:{stats_port}"
    backups = {APP / "bin" / name: ((APP / "bin" / name).read_bytes(), 0o755) for name in programs}
    backups[env_path] = (env_path.read_bytes(), 0o644)
    backups[profiles_path] = (old_profiles, stat.S_IMODE(profiles_path.stat().st_mode))
    dashboard = dashboard_assets(APP, DASHBOARD) if (CONFIG / "dashboard.json").is_file() else {}
    for path in dashboard:
        backups[path] = (path.read_bytes(), stat.S_IMODE(path.stat().st_mode)) if path.exists() else None
    theme_root = APP / "themes"
    previous_site = Path(settings["public_dir"]) if settings.get("public_dir") else None
    new_site = None
    restarting = False
    restarting_dashboard = False
    try:
        if args.theme:
            backups[config_path] = (config_path.read_bytes(), stat.S_IMODE(config_path.stat().st_mode))
            theme_root.mkdir(exist_ok=True, mode=0o755)
            new_site = Path(tempfile.mkdtemp(prefix=f"{args.theme}-", dir=theme_root))
            new_site.chmod(0o755)
            copy_public_site(SOURCE / "sites" / args.theme, new_site)
            settings.pop("public_upstream", None)
            settings["public_dir"] = str(new_site)
            write_json(config_path, settings, backups[config_path][1])
        for name, program in programs.items():
            atomic_write(APP / "bin" / name, program.read_bytes(), 0o755)
        for path, data in dashboard.items():
            atomic_write(path, data, 0o755 if path.name == STATS_BINARY else 0o644)
        env["WEB_STATS_PORT"] = stats_port
        if args.proxy_tag is not None:
            env["WEB_PROXY_TAG"] = args.proxy_tag
        write_backend_environment(env)
        write_json(profiles_path, profiles, backups[profiles_path][1])
        relay_check_config()
        restarting = True
        systemctl("restart", BACKEND, RELAY)
        relay_ready()
        if dashboard:
            restarting_dashboard = True
            systemctl("daemon-reload")
            systemctl("try-restart", DASHBOARD)
    except BaseException:
        for path, backup in backups.items():
            if backup is None:
                path.unlink(missing_ok=True)
            else:
                data, mode = backup
                atomic_write(path, data, mode)
        if restarting:
            quiet_systemctl("restart", BACKEND, RELAY)
        if restarting_dashboard:
            quiet_systemctl("daemon-reload")
            quiet_systemctl("try-restart", DASHBOARD)
        if new_site:
            shutil.rmtree(new_site, ignore_errors=True)
        raise
    if new_site and previous_site and previous_site.parent == theme_root:
        shutil.rmtree(previous_site, ignore_errors=True)
    status_line("WEB", "Upgrade complete · relay and backend ready", "ready")
    if (CONFIG / "dashboard.json").is_file():
        show_dashboard()


def check(args):
    relay_ready()
    settings = read_json(CONFIG / "relay.json")
    status_line("WEB", "Relay, backend and upstream RPC are ready", "ready")
    environment = backend_environment()
    if environment.get("WEB_STATS_PORT"):
        status_line("STATS", "WEB backend statistics responded", "ready")
        if environment.get("WEB_PROXY_TAG"):
            status_line("SPONSOR", "WEB backend loaded the proxy tag", "ready")
    if args.public:
        with HTTP.open("https://" + settings["public_hostname"] + "/", timeout=10) as response:
            status_line("HTTPS", f"{settings['public_hostname']} · HTTP {response.status}", "ready")
    show_dashboard()


def change_carrier(args):
    path = CONFIG / "profiles.json"
    previous = path.read_bytes()
    settings = json.loads(previous)
    profile_settings = settings["profiles"][0]
    if profile_settings["carrier_mode"] == args.mode:
        return
    profile_settings["carrier_mode"] = args.mode
    write_json(path, settings, 0o400)
    try:
        relay_check_config()
        systemctl("restart", RELAY)
        relay_ready()
    except Exception:
        atomic_write(path, previous, 0o400)
        quiet_systemctl("restart", RELAY)
        raise
    print(f"WEB carrier set to {args.mode}.")


def refresh(_args):
    previous = {name: (CONFIG / "telegram" / name).read_bytes() for name in TELEGRAM_FILES}
    current = download_telegram_config()
    if previous == current:
        return
    validate_telegram_config(APP / "bin/mtproto-proxy", current)
    service = subprocess.run(("systemctl", "is-active", "--quiet", BACKEND), check=False)
    if service.returncode not in (0, 3):
        service.check_returncode()
    running = service.returncode == 0
    restart_attempted = False
    try:
        write_telegram_config(current)
        if running:
            restart_attempted = True
            systemctl("restart", BACKEND)
            relay_ready()
    except Exception as error:
        try:
            write_telegram_config(previous)
            if restart_attempted:
                systemctl("restart", BACKEND)
                relay_ready()
        except Exception as rollback_error:
            raise RuntimeError(f"Refresh failed ({error}). Restoring backend readiness also failed: {rollback_error}") from rollback_error
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    install_parser = sub.add_parser("install")
    install_parser.add_argument("--domain", required=True, type=valid_hostname)
    site = install_parser.add_mutually_exclusive_group(required=True)
    site.add_argument("--site-dir", type=Path)
    site.add_argument("--site-upstream", type=valid_upstream)
    install_parser.add_argument("--caddyfile", type=Path, default=DEFAULT_CADDYFILE)
    install_parser.add_argument("--caddy-admin")
    install_parser.add_argument("--ports", nargs=3, type=valid_port, metavar=("RELAY", "ADMIN", "BACKEND"),
                                default=(18180, 18181, 12398))
    install_parser.add_argument("--stats-port", type=valid_port)
    install_parser.add_argument("--nat-info", type=valid_nat)
    install_parser.add_argument("--carrier", choices=CARRIERS, default="https")
    install_parser.add_argument("--proxy-tag", type=valid_proxy_tag, metavar="TAG", help="set the tag issued by @MTProxybot")
    install_parser.set_defaults(handler=install)
    sub.add_parser("prepare", help="install Caddy and build the WEB components").set_defaults(handler=prepare)
    start_parser = sub.add_parser("start", help="install or start WEB and wait for public HTTPS")
    start_parser.add_argument("domain", type=valid_hostname)
    start_parser.add_argument("--theme", choices=THEMES, help="select a bundled theme on first installation")
    mapping = start_parser.add_mutually_exclusive_group()
    mapping.add_argument("--public-ip", type=valid_public_ipv4)
    mapping.add_argument("--nat-info", type=valid_nat)
    start_parser.add_argument("--carrier", choices=CARRIERS)
    start_parser.add_argument("-P", "--proxy-tag", type=valid_proxy_tag, metavar="TAG",
                              help="load the tag issued by @MTProxybot on the WEB backend")
    start_parser.add_argument("--https-wait", type=valid_wait, default=90, metavar="SECONDS")
    start_parser.set_defaults(handler=start)
    upgrade_parser = sub.add_parser("upgrade")
    upgrade_parser.add_argument("--stats-port", type=valid_port)
    upgrade_parser.add_argument("--theme", choices=THEMES, help="replace the public site with a bundled theme")
    sponsor_tag = upgrade_parser.add_mutually_exclusive_group()
    sponsor_tag.add_argument("--proxy-tag", type=valid_proxy_tag, metavar="TAG", help="set the tag issued by @MTProxybot")
    sponsor_tag.add_argument("--clear-proxy-tag", dest="proxy_tag", action="store_const", const="",
                             help="remove the WEB proxy tag")
    upgrade_parser.set_defaults(handler=upgrade)
    check_parser = sub.add_parser("check")
    check_parser.add_argument("--public", action="store_true")
    check_parser.set_defaults(handler=check)
    sub.add_parser("link").set_defaults(handler=lambda _args: show_link())
    stats_parser = sub.add_parser("stats", help="manage the private browser dashboard")
    stats_actions = stats_parser.add_subparsers(dest="stats_action", required=True)
    stats_actions.add_parser("link", help="print the private dashboard URLs").set_defaults(handler=show_dashboard)
    stats_enable = stats_actions.add_parser("enable", help="publish statistics through WEB or standalone HTTP")
    stats_enable.add_argument("--ip", type=valid_public_ipv4, help="also publish over a public IPv4 TLS certificate")
    stats_enable.add_argument("--native-port", type=valid_port, help="the native proxy's -p statistics port")
    stats_enable.add_argument("--rotate", action="store_true", help="replace the dashboard key")
    stats_enable.add_argument("--update-caddy", action="store_true", help="update packaged Caddy if IP TLS needs it")
    stats_enable.add_argument("--caddyfile", type=Path, default=DEFAULT_CADDYFILE)
    stats_enable.add_argument("--caddy-admin")
    stats_enable.set_defaults(handler=enable_dashboard)
    stats_http = stats_actions.add_parser("enable-http", help="publish a native-only dashboard over IPv4 HTTP")
    stats_http.add_argument("--ip", type=valid_http_ipv4, help="override IPv4 detection for the dashboard URL")
    stats_http.add_argument("--port", type=valid_port, help="the HTTP dashboard port (default: 8080)")
    stats_http.add_argument("--native-port", type=valid_port, help="the native proxy's -p statistics port (default: 8888)")
    stats_http.add_argument("--rotate", action="store_true", help="replace the HTTP dashboard key")
    stats_http.set_defaults(handler=enable_http_dashboard)
    carrier_parser = sub.add_parser("carrier")
    carrier_parser.add_argument("mode", choices=CARRIERS)
    carrier_parser.set_defaults(handler=change_carrier)
    sub.add_parser("refresh").set_defaults(handler=refresh)
    args = parser.parse_args()
    if args.action == "check":
        args.handler(args)
        return
    if os.geteuid() != 0:
        parser.exit(1, "Run this command with sudo.\n")
    os.umask(0o022)
    with open("/run/lock/mtproxy-web.lock", "a", encoding="utf-8") as lockfile:
        fcntl.flock(lockfile, fcntl.LOCK_EX)
        args.handler(args)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        status_line("ERROR", str(error), "error", stream=sys.stderr)
        sys.exit(1)

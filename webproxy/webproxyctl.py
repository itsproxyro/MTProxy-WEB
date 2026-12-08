#!/usr/bin/env python3
"""Install and manage the independent WEB Proxy services on Ubuntu."""

import argparse
import contextlib
import fcntl
import ipaddress
import json
import os
from pathlib import Path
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
UNITS = (BACKEND, RELAY, "mtproxy-web-refresh.service", TIMER)
TELEGRAM_FILES = {
    "proxy-secret": "https://core.telegram.org/getProxySecret",
    "proxy-multi.conf": "https://core.telegram.org/getProxyConfig",
}
CARRIERS = ("https", "https-lanes", "websocket", "websocket-lanes")
BINARIES = ("tproxy-server", "mtproto-proxy")
SCRIPTS = ("run-backend.sh", "webproxyctl.py")
CADDY_IMPORT = f"import {CONFIG}/Caddyfile"
HTTP = build_opener(ProxyHandler({}))


def run(*command):
    subprocess.run(command, check=True)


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


def check_ports(ports):
    if len(set(ports)) != len(ports):
        raise ValueError("The three private ports must be different.")
    for port in ports:
        with socket.socket() as listener:
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                listener.bind(("127.0.0.1", port))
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


def write_backend_environment(settings):
    atomic_write(CONFIG / "backend.env", "".join(f"{key}={value}\n" for key, value in settings.items()))


def package_programs():
    source = Path(__file__).resolve().parent
    programs = {name: source / "build" / name for name in BINARIES}
    if any(not path.is_file() for path in programs.values()):
        raise ValueError("Build both programs with ./webproxy/build.sh first.")
    return programs | {name: source / name for name in SCRIPTS}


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
    if not 32 <= len(data["proxy-secret"]) <= 256:
        raise ValueError("Unexpected Telegram proxy-secret size.")
    routes = data["proxy-multi.conf"]
    if not re.search(rb"(?m)^default\s+-?\d+\s*;", routes) or not re.search(
        rb"(?m)^proxy_for\s+-?\d+\s+\d+\.\d+\.\d+\.\d+:\d+\s*;", routes
    ):
        raise ValueError("Unexpected Telegram routing configuration.")
    return data


def write_telegram_config(data):
    for name, content in data.items():
        atomic_write(CONFIG / "telegram" / name, content, 0o400)


def profile(port, carrier, secret):
    return {"profiles": [{
        "name": "default",
        "secret": secret,
        "backend": f"127.0.0.1:{port}",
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
    target = read_json(CONFIG / "profiles.json")["profiles"][0]["backend"]
    backend_port = int(target.rsplit(":", 1)[1])
    address = f"http://{config['admin_listen']}/readyz"
    stats_port = backend_environment().get("WEB_STATS_PORT")
    deadline = time.monotonic() + timeout
    while True:
        try:
            with socket.create_connection(("127.0.0.1", backend_port), timeout=1):
                pass
            with HTTP.open(address, timeout=1) as response:
                ready = response.status == 200
            if ready and stats_port:
                with HTTP.open(f"http://127.0.0.1:{stats_port}/stats", timeout=1) as response:
                    ready = response.status == 200 and b"\ntotal_connections\t" in response.read(65536)
            if ready:
                return
        except OSError:
            pass
        if time.monotonic() >= deadline:
            raise RuntimeError("The local WEB relay, MTProxy backend, or stats endpoint did not become ready.")
        time.sleep(0.25)


def show_link():
    domain = read_json(CONFIG / "relay.json")["public_hostname"]
    proxy_secret = (CONFIG / "client-secret").read_text().strip()
    print("tg://webproxy?" + urlencode({"server": domain, "secret": proxy_secret}))


def reload_caddy(caddy, path, admin):
    command = [caddy, "reload", "--config", str(path), "--adapter", "caddyfile"]
    if admin:
        command.extend(("--address", admin))
    run(*command)


def install(args):
    source = Path(__file__).resolve().parent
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
        write_json(CONFIG / "profiles.json", profile(backend_port, args.carrier, proxy_secret), 0o400)
        atomic_write(CONFIG / "client-secret", proxy_secret + "\n", 0o400)
        atomic_write(CONFIG / "token.key", secrets.token_bytes(32), 0o400)
        write_backend_environment({
            "WEB_BACKEND_PORT": backend_port, "WEB_STATS_PORT": stats_port, "WEB_NAT_INFO": args.nat_info,
        })
        write_telegram_config(telegram_data)
        atomic_write(CONFIG / "Caddyfile", caddy_site(args.domain, relay_port))
        atomic_write(CONFIG / "Caddyfile.before", original, 0o600)
        for unit in unit_paths:
            atomic_write(unit, (source / "systemd" / unit.name).read_bytes())
        relay_check_config()

        fd, candidate = tempfile.mkstemp(prefix=".mtproxy-web-validate-", dir=live_caddyfile.parent)
        try:
            with os.fdopen(fd, "wb") as stream:
                stream.write(updated)
            run(caddy, "validate", "--config", candidate, "--adapter", "caddyfile")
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
        systemctl("enable", BACKEND, RELAY)
        systemctl("enable", "--now", TIMER)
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

    print(f"WEB Proxy installed for {args.domain}. Caddy may still be obtaining its certificate.")
    print(f"MTProxy stats: http://127.0.0.1:{stats_port}/stats")
    show_link()


def upgrade(args):
    programs = package_programs()
    settings = read_json(CONFIG / "relay.json")
    env_path = CONFIG / "backend.env"
    env = backend_environment()
    reserved = (int(settings["listen"].rsplit(":", 1)[1]),
                int(settings["admin_listen"].rsplit(":", 1)[1]), int(env["WEB_BACKEND_PORT"]))
    current = int(env["WEB_STATS_PORT"]) if env.get("WEB_STATS_PORT") else None
    stats_port = choose_stats_port(args.stats_port, reserved, current)
    backups = {APP / "bin" / name: ((APP / "bin" / name).read_bytes(), 0o755) for name in programs}
    backups[env_path] = (env_path.read_bytes(), 0o644)
    restarting = False
    try:
        for name, program in programs.items():
            atomic_write(APP / "bin" / name, program.read_bytes(), 0o755)
        env["WEB_STATS_PORT"] = stats_port
        write_backend_environment(env)
        relay_check_config()
        restarting = True
        systemctl("restart", BACKEND, RELAY)
        relay_ready()
    except BaseException:
        for path, (data, mode) in backups.items():
            atomic_write(path, data, mode)
        if restarting:
            quiet_systemctl("restart", BACKEND, RELAY)
        raise
    print(f"WEB Proxy upgraded. MTProxy stats: http://127.0.0.1:{stats_port}/stats")


def check(args):
    relay_ready()
    settings = read_json(CONFIG / "relay.json")
    print("Local relay and backend listeners are ready.")
    stats_port = backend_environment().get("WEB_STATS_PORT")
    if stats_port:
        print(f"MTProxy stats responded: http://127.0.0.1:{stats_port}/stats")
    if args.public:
        with HTTP.open("https://" + settings["public_hostname"] + "/", timeout=10) as response:
            print(f"Public website responded with HTTPS {response.status}.")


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
    if previous != current:
        running = subprocess.run(("systemctl", "is-active", "--quiet", BACKEND), check=False).returncode == 0
        try:
            write_telegram_config(current)
            if running:
                systemctl("restart", BACKEND)
                relay_ready()
        except Exception:
            write_telegram_config(previous)
            if running:
                quiet_systemctl("restart", BACKEND)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    install_parser = sub.add_parser("install")
    install_parser.add_argument("--domain", required=True, type=valid_hostname)
    site = install_parser.add_mutually_exclusive_group(required=True)
    site.add_argument("--site-dir", type=Path)
    site.add_argument("--site-upstream", type=valid_upstream)
    install_parser.add_argument("--caddyfile", type=Path, default=Path("/etc/caddy/Caddyfile"))
    install_parser.add_argument("--caddy-admin")
    install_parser.add_argument("--ports", nargs=3, type=valid_port, metavar=("RELAY", "ADMIN", "BACKEND"),
                                default=(18180, 18181, 12398))
    install_parser.add_argument("--stats-port", type=valid_port)
    install_parser.add_argument("--nat-info", type=valid_nat, default="")
    install_parser.add_argument("--carrier", choices=CARRIERS, default="https")
    install_parser.set_defaults(handler=install)
    upgrade_parser = sub.add_parser("upgrade")
    upgrade_parser.add_argument("--stats-port", type=valid_port)
    upgrade_parser.set_defaults(handler=upgrade)
    check_parser = sub.add_parser("check")
    check_parser.add_argument("--public", action="store_true")
    check_parser.set_defaults(handler=check)
    sub.add_parser("link").set_defaults(handler=lambda _args: show_link())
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
        print(f"WEB Proxy: {error}", file=sys.stderr)
        sys.exit(1)

#!/usr/bin/env python3
"""Read MTProxy counters from loopback and serve the private status dashboard."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from dataclasses import dataclass
from datetime import datetime, timezone
from hmac import compare_digest
from http.client import HTTPConnection, HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import logging
import os
from pathlib import Path
import re
import sqlite3
import threading
import time
from urllib.parse import urlsplit


TOKEN = re.compile(r"[A-Za-z0-9_-]{43}", re.ASCII)
STATIC = {
    "": ("index.html", "text/html; charset=utf-8"),
    "dashboard.css": ("dashboard.css", "text/css; charset=utf-8"),
    "dashboard.js": ("dashboard.js", "text/javascript; charset=utf-8"),
}
HEADERS = {
    "Cache-Control": "no-store",
    "Referrer-Policy": "no-referrer",
    "X-Content-Type-Options": "nosniff",
    "X-Robots-Tag": "noindex, nofollow, noarchive",
    "Content-Security-Policy": "default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; "
                               "connect-src 'self'; img-src 'self' data:; frame-ancestors 'none'; "
                               "base-uri 'none'; form-action 'none'",
}
COUNTERS = {
    "pid": ("pid",),
    "active": ("active_connections",),
    "incoming": ("active_inbound_connections", "inbound_connections"),
    "outgoing": ("total_active_outbound_connections", "active_outbound_connections", "outbound_connections"),
    "ready": ("total_ready_outbound_connections", "ready_outbound_connections"),
    "connectionFailures": ("total_connect_failures",),
    "uptime": ("uptime",),
    "memory": ("vmrss_bytes",),
    "rxBytes": ("tcp_readv_bytes",),
    "txBytes": ("tcp_writev_bytes",),
}
RELAY_COUNTERS = {
    "sessions": ("tproxy_sessions_active", "tproxy_sessions_live"),
    "streams": ("tproxy_streams_active", "tproxy_streams_live"),
    "rxBytes": ("tproxy_bytes_up_total", "tproxy_bytes_up"),
    "txBytes": ("tproxy_bytes_down_total", "tproxy_bytes_down"),
}
MAX_BYTES = 2 * 1024 * 1024
SAMPLE_INTERVAL = 30
HISTORY_HOURS = 24


@dataclass(frozen=True)
class Endpoint:
    port: int | None
    relay: bool = False

    def snapshot(self):
        if self.port is None:
            return {"available": False, "reason": "unconfigured"}
        connection = HTTPConnection("127.0.0.1", self.port, timeout=1.5)
        try:
            connection.request("GET", "/metrics" if self.relay else "/stats",
                               headers={"Connection": "close"})
            response = connection.getresponse()
            raw = response.read(MAX_BYTES + 1)
            if response.status != 200 or len(raw) > MAX_BYTES:
                return {"available": False, "reason": "invalid"}
            report = raw.decode("utf-8", errors="replace")
            counters = parse_metrics(report, self.relay)
            if not counters or (not self.relay and ("active" not in counters or "pid" not in counters)):
                return {"available": False, "reason": "invalid"}
            return {"available": True, "values": counters, "raw": report}
        except (OSError, HTTPException):
            return {"available": False, "reason": "offline"}
        finally:
            connection.close()


def parse_metrics(report, relay=False):
    first_values = {}
    for line in report.splitlines():
        if line.startswith("#"):
            continue
        fields = line.split()
        if len(fields) == 2 and fields[1].isascii() and fields[1].isdecimal() and len(fields[1]) <= 20:
            first_values.setdefault(fields[0], int(fields[1]))

    values = {}
    for key, candidates in (RELAY_COUNTERS if relay else COUNTERS).items():
        for candidate in candidates:
            if candidate in first_values:
                values[key] = first_values[candidate]
                break
    if not relay:
        # "Special" connections belong to the client listeners. The aggregate
        # includes workers and excludes HTTP requests to the stats listener.
        if first_values.get("total_max_special_connections", 0) > 0:
            clients = first_values.get("total_special_connections")
            if clients is not None:
                values["clientConnections"] = clients
        elif not first_values.get("workers") and "incoming" in values and "http_connections" in first_values:
            values["clientConnections"] = max(0, values["incoming"] - first_values["http_connections"])
    return values


def record_hour(database, snapshot):
    stamp = datetime.fromisoformat(snapshot["sampledAt"])
    hour = int(stamp.timestamp()) // 3600
    first_hour = hour - HISTORY_HOURS + 1
    with database:
        database.execute("""
            CREATE TABLE IF NOT EXISTS hourly_connections (
                hour INTEGER NOT NULL,
                source TEXT NOT NULL,
                samples INTEGER NOT NULL,
                total INTEGER NOT NULL,
                peak INTEGER NOT NULL,
                PRIMARY KEY (hour, source)
            )
        """)
        for source in ("native", "web"):
            count = snapshot["sources"][source].get("values", {}).get("clientConnections")
            if count is None:
                continue
            database.execute("""
                INSERT INTO hourly_connections VALUES (?, ?, 1, ?, ?)
                ON CONFLICT(hour, source) DO UPDATE SET samples = samples + 1,
                    total = hourly_connections.total + excluded.total,
                    peak = MAX(hourly_connections.peak, excluded.peak)
            """, (hour, source, count, count))
        database.execute("DELETE FROM hourly_connections WHERE hour < ?", (first_hour,))
        rows = database.execute("""
            SELECT hour, source, samples, total, peak
            FROM hourly_connections WHERE hour BETWEEN ? AND ?
        """, (first_hour, hour)).fetchall()
    hours = {h: {"hour": datetime.fromtimestamp(h * 3600, timezone.utc).isoformat()}
             for h in range(hour, first_hour - 1, -1)}
    for h, source, samples, total, peak in rows:
        hours[h][source] = {"average": round(total / samples, 1), "peak": peak, "samples": samples}
    return list(hours.values())


def valid_port(value):
    if type(value) is not int or not 1 <= value <= 65535:
        raise ValueError("Invalid local stats port")
    return value


class Dashboard:
    def __init__(self, configuration, token, static_root, backend_env=None):
        if not TOKEN.fullmatch(token):
            raise ValueError("Invalid dashboard key")
        self.token = token
        self.port = valid_port(configuration["listen_port"])
        self.endpoints = {}
        for label in ("web", "native", "relay"):
            port = configuration.get(f"{label}_port")
            self.endpoints[label] = Endpoint(None if port is None else valid_port(port), label == "relay")
        self.assets = {url: ((static_root / name).read_bytes(), mime) for url, (name, mime) in STATIC.items()}
        self.backend_env = backend_env
        self.cache_lock = threading.Lock()
        self.expiry = 0
        self.latest = {}
        self.history = None

    def sample(self):
        with self.cache_lock:
            if time.monotonic() >= self.expiry:
                endpoints = self.endpoints.copy()
                if self.backend_env:
                    settings = dict(line.split("=", 1) for line in self.backend_env.read_text().splitlines() if "=" in line)
                    web_port = settings.get("WEB_STATS_PORT", "")
                    endpoints["web"] = Endpoint(valid_port(int(web_port)) if web_port else None)
                if endpoints["native"].port == endpoints["web"].port:
                    endpoints["native"] = Endpoint(None)
                with ThreadPoolExecutor(max_workers=3) as executor:
                    reports = executor.map(Endpoint.snapshot, endpoints.values())
                    sources = dict(zip(endpoints, reports))
                stamp = datetime.now(timezone.utc).isoformat()
                self.latest = {"sampledAt": stamp, "sources": sources}
                self.expiry = time.monotonic() + 2
            return self.latest

    def data(self):
        return json.dumps(self.sample() | {"history": self.history}, ensure_ascii=False).encode()

    def collect_history(self, location, stop):
        while not stop.is_set():
            try:
                with closing(sqlite3.connect(location)) as database:
                    self.history = record_hour(database, self.sample())
            except (OSError, ValueError, sqlite3.Error) as error:
                logging.warning("Could not save dashboard history: %s", error)
            stop.wait(SAMPLE_INTERVAL)


class DashboardHandler(BaseHTTPRequestHandler):
    def log_message(self, *_args):
        # The request target contains the private URL key.
        pass

    def do_GET(self):
        self.serve(head=False)

    def do_HEAD(self):
        self.serve(head=True)

    def serve(self, head):
        dashboard = self.server.dashboard
        try:
            path = urlsplit(self.path)
        except ValueError:
            self.reply(404, b"Not found\n", "text/plain; charset=utf-8", head)
            return
        parts = path.path.split("/", 3)
        if (path.netloc or path.query or path.fragment or len(parts) < 3 or parts[1] != "stats" or
                not TOKEN.fullmatch(parts[2]) or not compare_digest(parts[2], dashboard.token)):
            self.reply(404, b"Not found\n", "text/plain; charset=utf-8", head)
            return
        if len(parts) == 3:
            self.reply(308, b"", "text/plain", head, {"Location": path.path + "/"})
            return
        asset = parts[3]
        if asset == "data.json":
            self.reply(200, dashboard.data(), "application/json; charset=utf-8", head)
        elif asset in dashboard.assets:
            body, content_type = dashboard.assets[asset]
            self.reply(200, body, content_type, head)
        else:
            self.reply(404, b"Not found\n", "text/plain; charset=utf-8", head)

    def reply(self, status, body, content_type, head=False, extra=None):
        self.send_response(status)
        for name, value in (HEADERS | (extra or {})).items():
            self.send_header(name, value)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        if body and not head:
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                return


class DashboardServer(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 24

    def __init__(self, dashboard):
        self.dashboard = dashboard
        self.workers = threading.BoundedSemaphore(16)
        super().__init__(("127.0.0.1", dashboard.port), DashboardHandler)

    def get_request(self):
        connection, address = super().get_request()
        connection.settimeout(4)
        return connection, address

    def process_request(self, request, address):
        if not self.workers.acquire(blocking=False):
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, address)
        except BaseException:
            self.workers.release()
            raise

    def process_request_thread(self, request, address):
        try:
            super().process_request_thread(request, address)
        finally:
            self.workers.release()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--assets", type=Path, required=True)
    parser.add_argument("--backend-env", type=Path)
    args = parser.parse_args()
    credential = Path(os.environ["CREDENTIALS_DIRECTORY"]) / "dashboard.key"
    dashboard = Dashboard(json.loads(args.config.read_text()), credential.read_text().strip(), args.assets, args.backend_env)
    with DashboardServer(dashboard) as server:
        state = os.environ.get("STATE_DIRECTORY")
        stop = threading.Event()
        sampler = None
        if state:
            sampler = threading.Thread(target=dashboard.collect_history,
                                       args=(Path(state) / "connections.sqlite3", stop), daemon=True)
            sampler.start()
        try:
            server.serve_forever()
        finally:
            stop.set()
            if sampler:
                sampler.join()


if __name__ == "__main__":
    main()

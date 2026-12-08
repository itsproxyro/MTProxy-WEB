import argparse
import contextlib
from datetime import datetime, timedelta, timezone
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
from pathlib import Path
import sqlite3
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import dashboard_server as monitor
import webproxyctl as ctl


SOFTWARE = Path(ctl.__file__).resolve().parent
SAMPLE = (
    "pid\t14083\nuptime\t266\nactive_connections\t80\n"
    ">>>>>>connections>>>>>> start\nactive_inbound_connections\t4\nactive_outbound_connections\t76\n"
    "ready_outbound_connections\t76\ntotal_connect_failures\t0\nvmrss_bytes\t9709813\n"
    "tcp_readv_bytes\t401562\ntcp_writev_bytes\t406814\npid\t14084\n"
    "workers\t24\nhttp_connections\t1\ntotal_special_connections\t0\n"
    "total_max_special_connections\t132000\ntotal_ready_outbound_connections\t1900\n"
)
METRICS = "# TYPE tproxy_sessions_active gauge\ntproxy_sessions_active 2\ntproxy_streams_active 5\n"


class ExampleStats(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        sample = {"GET /stats": SAMPLE, "GET /metrics": METRICS}.get(f"GET {self.path}")
        if sample is None:
            self.send_error(404)
            return
        body = sample.encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def start_server(server, test):
    threading.Thread(target=server.serve_forever, daemon=True).start()
    test.addCleanup(server.server_close)
    test.addCleanup(server.shutdown)
    return server.server_address[1]


def fetch(port, path, method="GET"):
    connection = HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        connection.request(method, path)
        reply = connection.getresponse()
        return reply.status, dict(reply.getheaders()), reply.read()
    finally:
        connection.close()


class DashboardTests(unittest.TestCase):
    def setUp(self):
        self.sources = start_server(ThreadingHTTPServer(("127.0.0.1", 0), ExampleStats), self)
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.assets = Path(folder.name)
        for file, _ in monitor.STATIC.values():
            (self.assets / file).write_bytes((SOFTWARE / "stats" / file).read_bytes())
        self.token = "t" * 43
        self.path = "/stats/" + self.token
        self.dashboard = monitor.Dashboard({"listen_port": 19000, "web_port": self.sources,
                                            "native_port": 1, "relay_port": self.sources}, self.token, self.assets)
        self.dashboard.port = 0
        self.server = start_server(monitor.DashboardServer(self.dashboard), self)

    def test_only_the_key_opens_html_and_data(self):
        for path in ("/", "/stats", "/stats/", "/stats/" + "u" * 43 + "/",
                     "/stats/" + "u" * 43 + "/data.json", "/stats/dashboard.js",
                     "/stats/" + "u" * 43 + "/?key=" + self.token):
            response = fetch(self.server, path)
            self.assertEqual(response[0], 404, path)
            self.assertNotIn(SAMPLE.encode(), response[2])
        status, headers, body = fetch(self.server, self.path)
        self.assertEqual((status, headers["Location"], body), (308, self.path + "/", b""))
        status, headers, body = fetch(self.server, self.path + "/")
        self.assertEqual(status, 200)
        self.assertIn(b'lang="en" dir="ltr"', body)
        self.assertIn(b"Proxy status", body)
        self.assertEqual(headers["Cache-Control"], "no-store")
        self.assertEqual(headers["Referrer-Policy"], "no-referrer")
        self.assertNotIn(self.token.encode(), body)

    def test_complete_source_and_counters_are_separate(self):
        status, _, body = fetch(self.server, self.path + "/data.json")
        self.assertEqual(status, 200)
        sources = json.loads(body)["sources"]
        self.assertEqual(sources["web"]["raw"], SAMPLE)
        self.assertEqual(sources["web"]["values"]["pid"], 14083)
        self.assertEqual(sources["web"]["values"]["active"], 80)
        self.assertEqual(sources["web"]["values"]["clientConnections"], 0)
        self.assertEqual(sources["web"]["values"]["ready"], 1900)
        self.assertEqual(sources["web"]["values"]["memory"], 9709813)
        self.assertFalse(sources["native"]["available"])
        self.assertEqual(sources["relay"]["values"], {"sessions": 2, "streams": 5})
        legacy = "tproxy_sessions_live 2\ntproxy_streams_live 5\n"
        self.assertEqual(monitor.parse_metrics(legacy, relay=True), {"sessions": 2, "streams": 5})

    def test_serves_local_assets_and_rejects_traversal(self):
        for name in ("dashboard.js", "dashboard.css"):
            self.assertEqual(fetch(self.server, self.path + "/" + name)[0], 200)
        self.assertEqual(fetch(self.server, self.path + "/../../dashboard.key")[0], 404)
        self.assertEqual(fetch(self.server, self.path + "/data.json", "HEAD")[2], b"")

    def test_does_not_label_the_web_listener_as_native(self):
        self.dashboard.endpoints["native"] = monitor.Endpoint(self.sources)
        sources = json.loads(fetch(self.server, self.path + "/data.json")[2])["sources"]
        self.assertEqual(sources["native"], {"available": False, "reason": "unconfigured"})

    def test_legacy_single_process_excludes_the_stats_request(self):
        sample = "active_inbound_connections 4\nhttp_connections 1\nworkers 0\n"
        self.assertEqual(monitor.parse_metrics(sample)["clientConnections"], 3)
        self.assertNotIn("clientConnections", monitor.parse_metrics(sample.replace("workers 0", "workers 2")))

    def test_hourly_history_persists_zero_and_records_only_available_sources(self):
        location = self.assets / "connections.sqlite3"
        time = datetime(2026, 12, 8, 20, 1, tzinfo=timezone.utc)

        def sample(stamp, native=None, web=None):
            reports = {}
            for name, count in (("native", native), ("web", web)):
                reports[name] = ({"available": False} if count is None else
                                 {"available": True, "values": {"clientConnections": count}})
            return {"sampledAt": stamp.isoformat(), "sources": reports}

        with contextlib.closing(sqlite3.connect(location)) as database:
            monitor.record_hour(database, sample(time - timedelta(hours=24), native=9))
            monitor.record_hour(database, sample(time, native=0, web=3))
        with contextlib.closing(sqlite3.connect(location)) as database:
            history = monitor.record_hour(database, sample(time + timedelta(minutes=10), native=8))
            self.assertEqual(len(history), 24)
            self.assertEqual(history[0]["native"], {"average": 4.0, "peak": 8, "samples": 2})
            self.assertEqual(history[0]["web"], {"average": 3.0, "peak": 3, "samples": 1})
            self.assertEqual(set(history[1]), {"hour"})
            self.assertEqual(database.execute("SELECT COUNT(*) FROM hourly_connections").fetchone()[0], 2)
            history = monitor.record_hour(database, sample(time + timedelta(hours=1)))
            self.assertEqual(set(history[0]), {"hour"})
            self.assertEqual(history[1]["native"]["peak"], 8)


class DashboardSetupTests(unittest.TestCase):
    def test_caddy_route_is_idempotent_and_ip_route_is_explicit(self):
        original = ctl.caddy_site("proxy.example.com", 18180)
        older = ctl.dashboard_caddy(original, 18180, 18182, None, (2, 6, 2))
        self.assertIn("skip_log @mtproxy_stats", older)
        self.assertEqual(older, ctl.dashboard_caddy(older, 18180, 18182, None, (2, 6, 2)))
        updated = ctl.dashboard_caddy(older, 18180, 18182, "8.8.8.8", (2, 11, 9))
        self.assertIn("profile shortlived", updated)
        self.assertIn("https://8.8.8.8", updated)
        self.assertNotIn("skip_log", updated)
        self.assertEqual(updated, ctl.dashboard_caddy(updated, 18180, 18182, "8.8.8.8", (2, 11, 9)))

    def test_setup_rolls_back_caddy_and_key_on_failure(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            config = folder / "conf"
            app = folder / "app"
            config.mkdir()
            app.mkdir()
            root = folder / "Caddyfile"
            line = f"import {config}/Caddyfile"
            root.write_text(line + "\n")
            fragment = config / "Caddyfile"
            initial = ctl.caddy_site("proxy.example.com", 18180)
            fragment.write_text(initial)
            (config / "relay.json").write_text(json.dumps({
                "public_hostname": "proxy.example.com", "listen": "127.0.0.1:18180",
                "admin_listen": "127.0.0.1:18181",
            }))
            (config / "backend.env").write_text("WEB_STATS_PORT=18888\n")
            arguments = argparse.Namespace(caddyfile=root, caddy_admin=None, ip="8.8.8.8", native_port=8888,
                                           rotate=False, update_caddy=False)
            with patch.object(ctl, "CONFIG", config), patch.object(ctl, "APP", app), \
                 patch.object(ctl, "CADDY_IMPORT", line), patch.object(ctl.shutil, "which", return_value="/usr/bin/caddy"), \
                 patch.object(ctl, "caddy_version", return_value=(2, 11, 9)), patch.object(ctl, "check_ports"), \
                 patch.object(ctl, "dashboard_assets", return_value={}), patch.object(ctl.subprocess, "run"), \
                 patch.object(ctl, "run", side_effect=RuntimeError("config invalid")), \
                 contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(RuntimeError, "config invalid"):
                    ctl.enable_dashboard(arguments)
            self.assertEqual(fragment.read_text(), initial)
            self.assertFalse((config / "dashboard.key").exists())
            self.assertFalse((config / "dashboard.json").exists())


if __name__ == "__main__":
    unittest.main()

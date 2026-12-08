import argparse
import contextlib
import io
import ipaddress
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import webproxyctl as ctl


def args(**changes):
    values = dict(domain="proxy.example.com", public_ip=None, nat_info=None, theme=None,
                  carrier=None, https_wait=1, proxy_tag=None)
    return argparse.Namespace(**(values | changes))


class StartTests(unittest.TestCase):
    def test_manual_install_allows_omitted_nat(self):
        argv = ["webproxyctl.py", "install", "--domain", "proxy.example.com", "--site-dir", "/srv/site",
                "--proxy-tag", "A1" * 16]
        with patch.object(sys, "argv", argv), patch.object(ctl.os, "geteuid", return_value=0), \
             patch.object(ctl.os, "umask"), patch.object(ctl.fcntl, "flock"), \
             patch.object(ctl, "open", create=True, return_value=io.StringIO()), patch.object(ctl, "install") as install:
            ctl.main()
        self.assertIsNone(install.call_args.args[0].nat_info)
        self.assertEqual(install.call_args.args[0].proxy_tag, "a1" * 16)

    def test_proxy_tag_accepts_only_32_hexadecimal_characters(self):
        for value in ("", "a" * 31, "a" * 33, "g" * 32, "/channel", "a" * 32 + "\n"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                ctl.valid_proxy_tag(value)

    def test_start_accepts_the_short_proxy_tag_option(self):
        argv = ["webproxyctl.py", "start", "proxy.example.com", "-P", "B2" * 16]
        with patch.object(sys, "argv", argv), patch.object(ctl.os, "geteuid", return_value=0), \
             patch.object(ctl.os, "umask"), patch.object(ctl.fcntl, "flock"), \
             patch.object(ctl, "open", create=True, return_value=io.StringIO()), patch.object(ctl, "start") as start:
            ctl.main()
        self.assertEqual(start.call_args.args[0].proxy_tag, "b2" * 16)

    def test_relay_readiness_checks_the_running_backend_tag_state(self):
        with tempfile.TemporaryDirectory() as work:
            config = Path(work)
            (config / "relay.json").write_text(json.dumps({"admin_listen": "127.0.0.1:18181"}))
            env = {"WEB_BACKEND_PORT": 12398, "WEB_STATS_PORT": 18888, "WEB_PROXY_TAG": "a" * 32}

            class Response(io.BytesIO):
                status = 200

            with patch.object(ctl, "CONFIG", config), patch.object(ctl.socket, "create_connection"), \
                 patch.object(ctl.HTTP, "open") as http:
                for configured, loaded, ready in ((env["WEB_PROXY_TAG"], 0, False),
                                                  (env["WEB_PROXY_TAG"], 1, True),
                                                  ("", 1, False), ("", 0, True)):
                    ctl.write_backend_environment(env | {"WEB_PROXY_TAG": configured})
                    report = f"pid\t21\ntotal_connections\t0\nproxy_tag_set\t{loaded}\n".encode()
                    http.side_effect = [Response(b""), Response(report)]
                    if ready:
                        ctl.relay_ready(timeout=0)
                    else:
                        with self.assertRaises(RuntimeError):
                            ctl.relay_ready(timeout=0)

    def test_nat_detection_uses_route_source_and_explicit_public_ip(self):
        public = ipaddress.IPv4Address("8.8.4.4")
        entry = (socket.AF_INET, socket.SOCK_STREAM, 6, "", (str(public), 443))
        with patch.object(ctl.socket, "getaddrinfo", return_value=[entry]), \
             patch.object(ctl.socket, "socket") as probe, contextlib.redirect_stdout(io.StringIO()):
            probe.return_value.__enter__.return_value.getsockname.return_value = ("10.0.0.2", 51000)
            self.assertEqual(ctl.resolve_nat(args(public_ip=public)), "10.0.0.2:8.8.4.4")
            probe.return_value.__enter__.return_value.getsockname.return_value = (str(public), 51000)
            self.assertIsNone(ctl.resolve_nat(args()))
            with self.assertRaisesRegex(ValueError, "must point directly"):
                ctl.resolve_nat(args(public_ip=ipaddress.IPv4Address("8.8.8.8")))

    def test_port_preflight_allows_only_the_caddy_service(self):
        service = subprocess.CompletedProcess([], 0, stdout="793\n", stderr="")
        caddy = 'LISTEN 0 4096 *:443 *:* users:(("caddy",pid=793,fd=7))'
        native = 'LISTEN 0 4096 *:443 *:* users:(("mtproto-proxy",pid=281,fd=9))'
        with patch.object(ctl.subprocess, "run", return_value=service), \
             patch.object(ctl, "command_output", side_effect=[caddy, native]):
            ctl.check_public_ports()
            with self.assertRaisesRegex(ValueError, "mtproto-proxy"):
                ctl.check_public_ports()

    def test_prepare_installs_caddy_from_apt_and_builds(self):
        candidate = subprocess.CompletedProcess([], 0, stdout="Version: 2.10.2\n", stderr="")
        with tempfile.TemporaryDirectory() as work:
            config = Path(work) / "Caddyfile"
            config.touch()
            with patch.object(ctl, "DEFAULT_CADDYFILE", config), patch.object(ctl.Path, "is_dir", return_value=True), \
                 patch.object(ctl.platform, "machine", return_value="x86_64"), \
                 patch.object(ctl.shutil, "which", side_effect=["/usr/bin/apt-get", "/usr/bin/ss", None, "/usr/bin/caddy"]), \
                 patch.object(ctl, "check_public_ports") as ports, patch.object(ctl, "apt") as apt, \
                 patch.object(ctl, "missing_packages", return_value=["libssl-dev"]), \
                 patch.object(ctl.subprocess, "run", return_value=candidate), \
                 patch.object(ctl, "add_caddy_repository") as add_repo, patch.object(ctl, "run") as run:
                ctl.prepare(args())
        self.assertEqual([call.args for call in apt.call_args_list],
                         [("update",), ("install", "-y", "libssl-dev"), ("install", "-y", "caddy")])
        self.assertEqual(ports.call_count, 3)
        self.assertEqual([call.args[0] for call in run.call_args_list], ["/usr/bin/caddy", "systemctl", "bash"])
        add_repo.assert_not_called()

    def test_first_start_selects_a_site_and_prints_links_after_https(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            events = []
            with patch.object(ctl, "CONFIG", folder / "config"), patch.object(ctl, "APP", folder / "opt"), \
                 patch.object(ctl, "UNIT_DIR", folder / "systemd"), patch.object(ctl, "check_public_ports"), \
                 patch.object(ctl, "resolve_nat", return_value=None), patch.object(ctl, "prepare"), \
                 patch.object(ctl.secrets, "choice", return_value="privacy") as choice, patch.object(ctl, "install") as install, \
                 patch.object(ctl, "wait_for_https", side_effect=lambda *_: events.append("https")), \
                 patch.object(ctl, "show_link", side_effect=lambda **_: events.append("link")), \
                 contextlib.redirect_stdout(io.StringIO()):
                ctl.start(args(proxy_tag="a" * 32))
        choice.assert_called_once_with(("stillwater", "formline", "signal-room", "privacy"))
        self.assertEqual(install.call_args.args[0].site_dir.name, "privacy")
        self.assertIsNone(install.call_args.args[0].nat_info)
        self.assertEqual(install.call_args.args[0].proxy_tag, "a" * 32)
        self.assertEqual(events, ["https", "link"])

    def test_existing_start_skips_install_and_keeps_secret(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            (folder / "relay.json").write_text(json.dumps({"public_hostname": "proxy.example.com"}))
            secret = folder / "client-secret"
            secret.write_text("test-secret")
            with patch.object(ctl, "CONFIG", folder), patch.object(ctl, "check_public_ports"), \
                 patch.object(ctl, "systemctl") as systemctl, patch.object(ctl, "relay_ready"), \
                 patch.object(ctl, "resolve_nat") as detect, patch.object(ctl, "install") as install, \
                 patch.object(ctl, "wait_for_https"), contextlib.redirect_stdout(io.StringIO()) as output:
                ctl.start(args())
            install.assert_not_called()
            detect.assert_not_called()
            systemctl.assert_called_once_with("start", "caddy.service", ctl.BACKEND, ctl.RELAY, ctl.TIMER)
            self.assertEqual(secret.read_text(), "test-secret")
            self.assertIn("tg://webproxy?server=proxy.example.com&secret=test-secret", output.getvalue())

    def test_existing_start_applies_the_tag_with_only_a_backend_restart(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            (folder / "relay.json").write_text(json.dumps({"public_hostname": "proxy.example.com"}))
            secret = folder / "client-secret"
            secret.write_text("test-secret")
            env = folder / "backend.env"
            env.write_text("WEB_BACKEND_PORT=12398\nWEB_STATS_PORT=18888\n")
            launcher = folder / "bin/run-backend.sh"
            launcher.parent.mkdir()
            launcher.write_bytes(b"old launcher")
            launcher.chmod(0o755)
            original_env = env.read_bytes()
            previous_launcher = launcher.read_bytes()
            tag = "a" * 32

            with patch.object(ctl, "CONFIG", folder), patch.object(ctl, "APP", folder), \
                 patch.object(ctl, "check_public_ports"), patch.object(ctl, "wait_for_https"), \
                 patch.object(ctl, "systemctl") as systemctl, patch.object(ctl, "quiet_systemctl") as restore, \
                 patch.object(ctl, "relay_ready") as ready, patch.object(ctl, "install") as install, \
                 patch.object(ctl.subprocess, "run", return_value=subprocess.CompletedProcess([], 0)), \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                ready.side_effect = RuntimeError("Backend rejected the tag")
                with self.assertRaisesRegex(RuntimeError, "rejected"):
                    ctl.start(args(proxy_tag=tag))
                self.assertEqual(env.read_bytes(), original_env)
                self.assertEqual(launcher.read_bytes(), previous_launcher)
                restore.assert_called_once_with("restart", ctl.BACKEND)

                ready.side_effect = None
                systemctl.reset_mock()
                ctl.start(args(proxy_tag=tag))
                self.assertEqual([call.args for call in systemctl.call_args_list],
                                 [("restart", ctl.BACKEND), ("start", "caddy.service", ctl.RELAY, ctl.TIMER)])
                install.assert_not_called()
                self.assertEqual(ctl.backend_environment()["WEB_PROXY_TAG"], tag)
                self.assertEqual(ctl.backend_environment()["WEB_STATS_PORT"], "18888")
                self.assertEqual(launcher.read_bytes(), (ctl.SOURCE / "run-backend.sh").read_bytes())
                self.assertTrue(launcher.stat().st_mode & 0o100)
                self.assertEqual(secret.read_text(), "test-secret")
                self.assertIn("tg://webproxy?server=proxy.example.com&secret=test-secret", output.getvalue())

    def test_https_rejects_an_unrelated_website(self):
        class Response(io.BytesIO):
            status = 200

            def geturl(self):
                return "https://proxy.example.com/"

        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            (folder / "site").mkdir()
            (folder / "site/index.html").write_bytes(b"expected")
            (folder / "relay.json").write_text(json.dumps({"public_dir": str(folder / "site")}))
            with patch.object(ctl, "APP", folder), patch.object(ctl, "CONFIG", folder), \
                 patch.object(ctl.HTTP, "open", return_value=Response(b"different")), \
                 patch.object(ctl.time, "monotonic", side_effect=[0, 0, 2]):
                with self.assertRaisesRegex(RuntimeError, "different website"):
                    ctl.wait_for_https("proxy.example.com", 1)

    def test_upgrade_with_new_theme_and_revert_on_failure(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            config = root / "config"
            config.mkdir()
            app = root / "app"
            (app / "bin").mkdir(parents=True)
            (app / "site").mkdir()
            (app / "site/index.html").write_text("My old public site")
            (app / "bin/tproxy-server").write_bytes(b"old")
            (config / "client-secret").write_text("preserved")
            (config / "backend.env").write_text("WEB_BACKEND_PORT=12398\nWEB_STATS_PORT=18888\nWEB_NAT_INFO=\n")
            settings_path = config / "relay.json"
            settings_path.write_text(json.dumps({
                "public_hostname": "proxy.example.com", "listen": "127.0.0.1:18180",
                "admin_listen": "127.0.0.1:18181", "public_dir": str(app / "site"),
            }))
            new_program = root / "relay"
            new_program.write_bytes(b"new C")
            with patch.object(ctl, "APP", app), patch.object(ctl, "CONFIG", config), \
                 patch.object(ctl, "package_programs", return_value={"tproxy-server": new_program}), \
                 patch.object(ctl, "relay_check_config"), patch.object(ctl, "systemctl"), \
                 patch.object(ctl, "quiet_systemctl"), contextlib.redirect_stdout(io.StringIO()):
                old_settings = settings_path.read_bytes()
                with patch.object(ctl, "relay_ready", side_effect=RuntimeError("Failed to start")):
                    with self.assertRaisesRegex(RuntimeError, "Failed to start"):
                        ctl.upgrade(argparse.Namespace(stats_port=None, theme="privacy", proxy_tag=None))
                    self.assertEqual((app / "bin/tproxy-server").read_bytes(), b"old")
                    self.assertEqual(settings_path.read_bytes(), old_settings)
                    self.assertEqual(list((app / "themes").iterdir()), [])
                with patch.object(ctl, "relay_ready"):
                    ctl.upgrade(argparse.Namespace(stats_port=None, theme="formline", proxy_tag=None))
                site = Path(ctl.read_json(settings_path)["public_dir"])
                self.assertIn("Formline", (site / "index.html").read_text())
                self.assertFalse((site / "privacy").exists())
                with patch.object(ctl, "relay_ready"):
                    ctl.upgrade(argparse.Namespace(stats_port=None, theme="privacy", proxy_tag=None))
                privacy = Path(ctl.read_json(settings_path)["public_dir"])
                self.assertIn("Privacy Center", (privacy / "index.html").read_text())
                self.assertTrue((privacy / "privacy.txt").is_file())
                self.assertFalse((privacy / "privacy").exists())
                self.assertFalse(site.exists())
                self.assertEqual((config / "client-secret").read_text(), "preserved")
                self.assertEqual((app / "site/index.html").read_text(), "My old public site")
                self.assertEqual((app / "bin/tproxy-server").read_bytes(), b"new C")

    def test_upgrade_refreshes_the_installed_dashboard_and_restores_it_on_failure(self):
        with tempfile.TemporaryDirectory() as work:
            config = Path(work)
            (config / "backend.env").write_text("WEB_BACKEND_PORT=12398\nWEB_STATS_PORT=18888\n")
            (config / "relay.json").write_text(json.dumps({
                "listen": "127.0.0.1:18180", "admin_listen": "127.0.0.1:18181",
            }))
            dashboard_config = config / "dashboard.json"
            dashboard_config.write_text("{}")
            assets = config / "dashboard.js"
            assets.write_bytes(b"old")
            arguments = argparse.Namespace(stats_port=None, theme=None, proxy_tag=None)

            def failing_restart(operation, *_):
                if operation == "try-restart":
                    raise RuntimeError("Dashboard restart failed")

            with patch.object(ctl, "CONFIG", config), patch.object(ctl, "package_programs", return_value={}), \
                 patch.object(ctl, "dashboard_assets", return_value={assets: b"new"}), \
                 patch.object(ctl, "relay_check_config"), patch.object(ctl, "relay_ready"), \
                 patch.object(ctl, "quiet_systemctl"), patch.object(ctl, "show_dashboard"), \
                 patch.object(ctl, "systemctl", side_effect=failing_restart) as systemctl, \
                 contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(RuntimeError, "Dashboard restart failed"):
                    ctl.upgrade(arguments)
                self.assertEqual(assets.read_bytes(), b"old")
                systemctl.side_effect = None
                ctl.upgrade(arguments)
                systemctl.assert_called_with("try-restart", ctl.DASHBOARD)
                self.assertEqual(assets.read_bytes(), b"new")
                self.assertEqual(dashboard_config.read_text(), "{}")

    def test_upgrade_sets_preserves_clears_and_restores_the_proxy_tag(self):
        with tempfile.TemporaryDirectory() as work:
            config = Path(work)
            env = config / "backend.env"
            env.write_text("WEB_BACKEND_PORT=12398\nWEB_STATS_PORT=18888\n")
            (config / "relay.json").write_text(json.dumps({
                "listen": "127.0.0.1:18180", "admin_listen": "127.0.0.1:18181",
            }))
            with patch.object(ctl, "CONFIG", config), patch.object(ctl, "package_programs", return_value={}), \
                 patch.object(ctl, "relay_check_config"), patch.object(ctl, "relay_ready") as ready, \
                 patch.object(ctl, "systemctl"), patch.object(ctl, "quiet_systemctl"), \
                 contextlib.redirect_stdout(io.StringIO()):
                for tag, expected in (("a" * 32, "a" * 32), (None, "a" * 32), ("", "")):
                    ctl.upgrade(argparse.Namespace(stats_port=None, theme=None, proxy_tag=tag))
                    self.assertEqual(ctl.backend_environment()["WEB_PROXY_TAG"], expected)
                previous = env.read_bytes()
                ready.side_effect = RuntimeError("Backend did not load the tag")
                with self.assertRaisesRegex(RuntimeError, "did not load"):
                    ctl.upgrade(argparse.Namespace(stats_port=None, theme=None, proxy_tag="b" * 32))
                self.assertEqual(env.read_bytes(), previous)


if __name__ == "__main__":
    unittest.main()

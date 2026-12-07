"""Runs the host daemon against a local ffmpeg RTMP server and checks what arrives."""
import json
import os
import random
import shutil
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BINARY = ROOT / "build" / "prospero-cast-host"
KEY = "unit-test-key"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait(predicate, seconds=20, what="condition"):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        value = predicate()
        if value:
            return value
        time.sleep(0.2)
    raise AssertionError(f"timed out waiting for {what}")


class TlsProxy:
    """Terminates TLS in front of the plain RTMP server."""

    def __init__(self, cert, key, target):
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(cert, key)
        self.target = target
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port = self.server.getsockname()[1]
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                raw, _ = self.server.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(raw,), daemon=True).start()

    def serve(self, raw):
        try:
            client = self.context.wrap_socket(raw, server_side=True)
            upstream = socket.create_connection(("127.0.0.1", self.target))
        except OSError:
            raw.close()
            return
        # One thread per SSL object: poll both directions.
        client.settimeout(0.01)
        upstream.settimeout(0.01)
        try:
            while True:
                for source, sink in ((client, upstream), (upstream, client)):
                    try:
                        data = source.recv(65536)
                    except (TimeoutError, ssl.SSLWantReadError):
                        continue
                    if not data:
                        return
                    sink.settimeout(5)
                    sink.sendall(data)
                    sink.settimeout(0.01)
        except OSError:
            pass
        finally:
            client.close()
            upstream.close()


class Base(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.processes = []
        self.addCleanup(self.kill)
        self.port = free_port()
        self.env = dict(os.environ)

    def kill(self):
        for p in self.processes:
            if p.poll() is None:
                p.kill()
            p.wait()

    def daemon(self):
        p = subprocess.Popen([BINARY, "--data", self.dir / "data", "--port", str(self.port)],
                             env=self.env, stdout=subprocess.DEVNULL)
        self.processes.append(p)
        wait(lambda: self.try_status(), what="web panel")
        return p

    def request(self, path, body=None, headers=None, method=None):
        if headers is None:
            headers = {"X-PS5Stream": "1"} if body is not None else {}
        data = None if body is None else (body if isinstance(body, bytes) else json.dumps(body).encode())
        r = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=data, headers=headers, method=method)
        try:
            with urllib.request.urlopen(r, timeout=15) as response:
                return response.status, response.read().decode()
        except urllib.error.HTTPError as e:
            return e.code, e.read().decode()

    def status(self):
        return json.loads(self.request("/api/status")[1])

    def try_status(self):
        try:
            return self.status()
        except OSError:
            return None

    def rtmp_server(self, port, name):
        out = self.dir / name
        p = subprocess.Popen(["ffmpeg", "-nostdin", "-v", "error", "-y", "-listen", "1", "-f", "flv",
                              "-i", f"rtmp://127.0.0.1:{port}/live/{KEY}", "-c", "copy", "-f", "flv", out],
                             stdout=subprocess.DEVNULL)
        self.processes.append(p)
        time.sleep(0.7)
        return p, out

    def check_recording(self, path, width, height, fps, min_seconds):
        probe = json.loads(subprocess.run(
            ["ffprobe", "-v", "error", "-count_frames", "-show_streams", "-of", "json", path],
            check=True, capture_output=True, text=True).stdout)
        streams = {s["codec_type"]: s for s in probe["streams"]}
        video, audio = streams["video"], streams["audio"]
        self.assertEqual((video["codec_name"], video["width"], video["height"]), ("h264", width, height))
        self.assertEqual((audio["codec_name"], audio["sample_rate"], audio["channels"]), ("aac", "48000", 2))
        self.assertGreaterEqual(int(video["nb_read_frames"]), fps * min_seconds)
        decode = subprocess.run(["ffmpeg", "-v", "error", "-xerror", "-i", path, "-f", "null", "-"],
                                capture_output=True, text=True)
        self.assertEqual((decode.returncode, decode.stderr), (0, ""))

    def pixels(self, path, frame, width, height):
        raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-vf", f"select=eq(n\\,{frame})",
                              "-frames:v", "1", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"],
                             check=True, capture_output=True).stdout
        self.assertEqual(len(raw), width * height * 3 // 2)
        return raw[:width * height]


class Streaming(Base):
    def run_stream(self, preset, width, height, fps, kbps, url, server_port, seconds=5):
        server, out = self.rtmp_server(server_port, preset + ".flv")
        self.assertEqual(self.request("/api/config", {"output": "rtmp", "url": url, "key": KEY, "preset": preset})[0], 200)
        self.assertEqual(self.request("/api/start", {})[0], 200)
        wait(lambda: self.status()["state"] == "live", what="live state")
        time.sleep(seconds)
        status = self.status()
        self.assertEqual(status["state"], "live", status)
        self.assertAlmostEqual(status["fps"], fps, delta=fps * 0.15)
        self.assertAlmostEqual(status["kbps"], kbps, delta=kbps * 0.15)
        self.assertEqual(status["dropped"], 0)
        self.assertNotIn(KEY, json.dumps(status))
        started = time.monotonic()
        self.assertEqual(self.request("/api/stop", {})[0], 200)
        self.assertLess(time.monotonic() - started, 5)
        self.assertEqual(self.status()["state"], "idle")
        server.wait(timeout=15)
        self.check_recording(out, width, height, fps, seconds - 1)
        return out

    def check_picture(self, out, width, height):
        # Key frame: eight flat vertical bars, identical on every row.
        first = self.pixels(out, 0, width, height)
        row = first[:width]
        expected = [180, 162, 131, 112, 84, 65, 35, 16]
        self.assertEqual([row[width * (2 * i + 1) // 16] for i in range(8)], expected)
        for y in (17, height // 2, height - 1):
            self.assertEqual(first[y * width:(y + 1) * width], row)
        # A later frame holds exactly one white block, and it moves.
        a, b = self.pixels(out, 20, width, height), self.pixels(out, 45, width, height)
        self.assertEqual(a.count(235), 48 * 48)
        self.assertEqual(b.count(235), 48 * 48)
        self.assertNotEqual(a.index(235), b.index(235))

    def test_every_preset(self):
        self.daemon()
        for preset, w, h, fps, kbps in (("720p30", 1280, 720, 30, 3500), ("720p60", 1280, 720, 60, 5000),
                                        ("1080p30", 1920, 1080, 30, 6000), ("1080p60", 1920, 1080, 60, 9000)):
            with self.subTest(preset):
                port = free_port()
                out = self.run_stream(preset, w, h, fps, kbps, f"rtmp://127.0.0.1:{port}/live", port)
                self.check_picture(out, w, h)

    def certificate(self, name):
        cert, key = self.dir / f"{name}.pem", self.dir / f"{name}.key"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                        "-subj", "/CN=test", "-addext", "subjectAltName=IP:127.0.0.1",
                        "-keyout", key, "-out", cert], check=True, capture_output=True)
        return cert, key

    def test_rtmps(self):
        cert, key = self.certificate("good")
        self.env["PS5STREAM_CA_FILE"] = str(cert)
        self.daemon()
        port = free_port()
        proxy = TlsProxy(cert, key, port)
        self.addCleanup(proxy.server.close)
        self.run_stream("720p30", 1280, 720, 30, 3500, f"rtmps://127.0.0.1:{proxy.port}/live", port)

    def test_rtmps_rejects_untrusted_certificate(self):
        trusted, _ = self.certificate("trusted")
        cert, key = self.certificate("other")
        self.env["PS5STREAM_CA_FILE"] = str(trusted)
        self.daemon()
        proxy = TlsProxy(cert, key, free_port())
        self.addCleanup(proxy.server.close)
        self.request("/api/config", {"output": "rtmp", "url": f"rtmps://127.0.0.1:{proxy.port}/live", "key": KEY})
        self.request("/api/start", {})
        wait(lambda: "certificate" in self.status()["error"], what="certificate error")

    def test_reconnects_after_server_loss(self):
        self.daemon()
        port = free_port()
        server, _ = self.rtmp_server(port, "first.flv")
        self.request("/api/config", {"output": "rtmp", "url": f"rtmp://127.0.0.1:{port}/live", "key": KEY})
        self.request("/api/start", {})
        wait(lambda: self.status()["state"] == "live", what="live state")
        server.kill()
        server.wait()
        wait(lambda: self.status()["state"] != "live", what="loss to be noticed")
        _, second = self.rtmp_server(port, "second.flv")
        wait(lambda: self.status()["state"] == "live", 40, "reconnect")
        time.sleep(3)
        self.assertEqual(self.status()["reconnects"], 1)
        self.request("/api/stop", {})
        self.processes[-1].wait(timeout=15)
        self.check_recording(second, 1280, 720, 30, 2)
        log = "\n".join(self.status()["log"])
        self.assertIn("переподключаюсь", log)
        self.assertNotIn(KEY, log)

    def test_slow_uplink_drops_frames_and_stays_decodable(self):
        self.daemon()
        port = free_port()
        server, out = self.rtmp_server(port, "slow.flv")
        listener = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(listener.close)

        def throttle():  # about 1.5 Mbit/s towards the server
            client, _ = listener.accept()
            client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
            upstream = socket.create_connection(("127.0.0.1", port))

            def back():
                try:
                    while data := upstream.recv(4096):
                        client.sendall(data)
                except OSError:
                    pass
            threading.Thread(target=back, daemon=True).start()
            try:
                while data := client.recv(9600):
                    upstream.sendall(data)
                    time.sleep(len(data) / 190000)
                upstream.shutdown(socket.SHUT_WR)
            except OSError:
                pass

        threading.Thread(target=throttle, daemon=True).start()
        self.request("/api/config", {"output": "rtmp", "url": f"rtmp://127.0.0.1:{listener.getsockname()[1]}/live", "key": KEY})
        self.request("/api/start", {})
        wait(lambda: self.status()["dropped"] > 30, 40, "dropped frames")
        status = self.status()
        self.assertEqual(status["state"], "live", status)
        self.assertLess(status["kbps"], 3000)
        started = time.monotonic()
        self.request("/api/stop", {})
        self.assertLess(time.monotonic() - started, 5)
        server.kill()
        server.wait()
        decode = subprocess.run(["ffprobe", "-v", "error", "-count_frames", "-select_streams", "v",
                                 "-show_entries", "stream=nb_read_frames", "-of", "csv=p=0", out],
                                capture_output=True, text=True)
        self.assertGreater(int(decode.stdout.strip().strip(",")), 0)

    def test_stop_while_server_is_silent(self):
        self.daemon()
        with socket.create_server(("127.0.0.1", 0)) as silent:
            self.request("/api/config", {"output": "rtmp", "url": f"rtmp://127.0.0.1:{silent.getsockname()[1]}/live", "key": KEY})
            self.request("/api/start", {})
            time.sleep(1)
            started = time.monotonic()
            self.request("/api/stop", {})
            self.assertLess(time.monotonic() - started, 2)


class Panel(Base):
    def test_config_keeps_key_secret_and_bound_to_server(self):
        self.daemon()
        code, text = self.request("/api/config", {"output": "rtmp", "key": KEY, "preset": "1080p60", "volume": 40, "audio": False})
        self.assertEqual(code, 200, text)
        shown = self.request("/api/config")[1]
        self.assertNotIn(KEY, shown)
        self.assertTrue(json.loads(shown)["key_set"])
        saved = self.dir / "data" / "config.json"
        self.assertEqual(saved.stat().st_mode & 0o777, 0o600)
        self.assertEqual(json.loads(saved.read_text())["key"], KEY)
        # YouTube plain to TLS keeps the key; any other server forgets it.
        self.request("/api/config", {"output": "rtmp", "url": "rtmps://a.rtmps.youtube.com/live2", "key": ""})
        self.assertTrue(json.loads(self.request("/api/config")[1])["key_set"])
        self.request("/api/config", {"output": "rtmp", "url": "rtmp://example.invalid/app"})
        self.assertFalse(json.loads(self.request("/api/config")[1])["key_set"])
        self.assertEqual(self.request("/api/start", {})[0], 409)

    def test_bad_input_and_cross_site_requests(self):
        self.daemon()
        for body in ({"url": "http://x/y"}, {"url": "rtmp://host"}, {"url": "rtmp://u@host/a"},
                     {"url": "rtmp://host:99999/a"}, {"preset": "4k"}, {"key": "has space"},
                     {"key": "k" * 400}, b"not json", b'{"url":{"a":1}}'):
            self.assertEqual(self.request("/api/config", body)[0], 400, body)
        self.assertEqual(self.request("/api/quit", {}, headers={})[0], 403)
        self.assertEqual(self.request("/api/status", headers={"Host": "evil.example"})[0], 403)
        self.assertIn("ProsperoCast", self.request("/")[1])
        self.assertEqual(self.request("/api/probe", {})[0], 200)

    def raw(self, payload):
        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as s:
            try:
                s.sendall(payload)
                s.shutdown(socket.SHUT_WR)
                while s.recv(65536):
                    pass
            except OSError:
                pass

    def test_browser_like_load(self):
        daemon = self.daemon()
        # Idle preconnects, a favicon and polling at the same time.
        idle = [socket.create_connection(("127.0.0.1", self.port)) for _ in range(6)]
        results = []

        def browse():
            for _ in range(40):
                results.append(self.request("/favicon.ico")[0])
                results.append(self.request("/api/status")[0])
        threads = [threading.Thread(target=browse) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual((results.count(204), results.count(200)), (160, 160))
        for s in idle:
            s.close()
        self.assertIsNone(daemon.poll())

    def test_overload_answers_and_recovers(self):
        self.daemon()
        idle = [socket.create_connection(("127.0.0.1", self.port)) for _ in range(16)]
        time.sleep(0.5)
        self.assertEqual(self.request("/api/status")[0], 503)
        # Idle connections are dropped by the server without the client doing anything.
        wait(lambda: self.request("/api/status")[0] == 200, 15, "idle connections to expire")
        for s in idle:
            s.close()

    def test_broken_requests(self):
        daemon = self.daemon()
        rng = random.Random(1)
        post = b"POST /api/config HTTP/1.1\r\nHost: localhost\r\nX-PS5Stream: 1\r\n"
        cases = [b"", b"\r\n\r\n", b"GET", b"GET / HTTP/1.1\r\n", b"\0" * 100 + b"\r\n\r\n",
                 b"A" * 9000, post + b"Content-Length: 99999999999999999999\r\n\r\n",
                 post + b"Content-Length: -1\r\n\r\n", post + b"Content-Length: 50\r\n\r\n{",
                 b"GET /" + b"a" * 500 + b" HTTP/1.1\r\nHost: " + b"[" * 300 + b"\r\n\r\n"]
        base = b'{"url":"rtmp://h/a","key":"k\\u0041","preset":"720p30","audio":true,"volume":5,"lang":"en"}'
        for _ in range(600):
            body = bytearray(base[:rng.randrange(len(base) + 1)])
            for _ in range(rng.randrange(5)):
                if body:
                    body[rng.randrange(len(body))] = rng.choice(b'{}[]",:\\u0\x00\xff ')
            cases.append(post + b"Content-Length: %d\r\n\r\n" % len(body) + bytes(body))
        for case in cases:
            self.raw(case)
        # The client leaves before the large answer is written (SIGPIPE).
        for _ in range(50):
            s = socket.create_connection(("127.0.0.1", self.port))
            s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            s.close()
        wait(lambda: self.request("/api/status")[0] == 200, 15, "server to stay usable")
        self.assertIsNone(daemon.poll())

    def test_restart_replaces_running_copy_and_settings_survive(self):
        first = self.daemon()
        self.request("/api/config", {"output": "rtmp", "key": KEY, "preset": "720p60"})
        self.daemon()
        self.assertEqual(first.wait(timeout=15), 0)
        wait(lambda: self.try_status(), what="replacement")
        self.assertEqual(json.loads(self.request("/api/config")[1])["preset"], "720p60")
        self.request("/api/quit", {})
        self.assertEqual(self.processes[-1].wait(timeout=10), 0)


if __name__ == "__main__":
    unittest.main()

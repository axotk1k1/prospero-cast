"""DASH upload: the host daemon replays generated VP9 and Opus records to a local server."""
import base64
import json
import re
import shutil
import ssl
import struct
import subprocess
import threading
import time
import unittest
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from tests.test_e2e import Base, wait

SECRET = "unit-test-cid"
NS = "{urn:mpeg:dash:schema:mpd:2011}"


def record(meta, data):
    body = struct.pack("<4I", len(meta), 0x100000, len(data), 0) + meta + data
    return struct.pack("<4sIQ", b"SREC", len(body), 0) + body


def ivf_frames(data):
    at = 32
    while at < len(data):
        n = struct.unpack_from("<I", data, at)[0]
        yield data[at + 12:at + 12 + n]
        at += 12 + n


def ogg_packets(data):
    at, packet = 0, b""
    while at < len(data):
        count = data[at + 26]
        table = data[at + 27:at + 27 + count]
        at += 27 + count
        for size in table:
            packet += data[at:at + size]
            at += size
            if size < 255:
                yield packet
                packet = b""


def make_records(directory, seconds, declared=(640, 360)):
    """Recordings laid out as ps5-shm-watch saves them, from a generated clip."""
    ivf, ogg = directory / "v.ivf", directory / "a.opus"
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=60000/1001", "-t",
                    str(seconds), "-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-g", "30",
                    "-keyint_min", "30", "-auto-alt-ref", "0", "-pix_fmt", "yuv420p", ivf], check=True)
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000", "-t",
                    str(seconds), "-ac", "2", "-c:a", "libopus", "-frame_duration", "20", ogg], check=True)
    video = b""
    for n, frame in enumerate(ivf_frames(ivf.read_bytes())):
        meta = bytearray(0x480)
        struct.pack_into("<Q", meta, 0x18, 7_000_000 + 4004 * n)
        struct.pack_into("<I", meta, 0x30, n + 1)
        struct.pack_into("<II", meta, 0x4C, *declared)
        video += record(bytes(meta), frame)
    audio = b"".join(record(struct.pack("<QQ", 0, 7_000_000 + 4800 * n), p)
                     for n, p in enumerate(list(ogg_packets(ogg.read_bytes()))[2:]))
    (directory / "video.rec").write_bytes(video)
    (directory / "audio.rec").write_bytes(audio)
    return directory / "video.rec", directory / "audio.rec"


class Ingest:
    """Records PUT requests; answers with the queued statuses first, then 200."""

    def __init__(self, tls=None, statuses=()):
        self.requests, self.statuses = [], list(statuses)
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_PUT(self):
                body = self.rfile.read(int(self.headers["Content-Length"]))
                status = outer.statuses.pop(0) if outer.statuses else 200
                outer.requests.append((self.path, body, status))
                self.send_response(status)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def log_message(self, *a):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        if tls:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(*tls)
            self.server.socket = context.wrap_socket(self.server.socket, server_side=True)
        scheme = "https" if tls else "http"
        self.base = f"{scheme}://127.0.0.1:{self.server.server_address[1]}/dash_upload?cid={SECRET}&copy=0&file="
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()

    def accepted(self):
        return [(p.split("file=")[1], body) for p, body, status in self.requests if status == 200]


def assemble(test, accepted):
    """Checks the manifest and segments and returns them as one WebM file's bytes."""
    test.assertEqual(accepted[0][0], "dash.mpd")
    mpd = ET.fromstring(accepted[0][1])
    template = mpd.find(f".//{NS}SegmentTemplate")
    test.assertEqual((mpd.get("type"), mpd.get("minimumUpdatePeriod")), ("dynamic", "PT60S"))
    test.assertEqual(mpd.find(f".//{NS}AdaptationSet").get("mimeType"), "video/webm")
    test.assertEqual(template.get("media"), f"/dash_upload?cid={SECRET}&copy=0&file=media-$Number%09d$.webm")
    prefix = "data:video/webm;base64,"
    test.assertTrue(template.get("initialization").startswith(prefix))
    init = base64.b64decode(template.get("initialization")[len(prefix):])
    segments = [(n, b) for n, b in accepted if n != "dash.mpd"]
    numbers = [int(re.fullmatch(r"media-(\d{9})\.webm", n)[1]) for n, _ in segments]
    test.assertEqual(numbers, list(range(int(template.get("startNumber")), numbers[-1] + 1)))
    for _, body in segments:
        test.assertEqual(body[:4], b"\x1f\x43\xb6\x75")  # exactly one cluster
        test.assertLess(len(body), 10 * 1024 * 1024)
    return init, segments


def frames_of(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries",
                          "packet=pts_time,flags", "-of", "csv=p=0", path], check=True, capture_output=True, text=True)
    return [(float(line.split(",")[0]), "K" in line.split(",")[1]) for line in out.stdout.split()]


class Dash(Base):
    def prepare(self):
        video, audio = make_records(self.dir, 7)
        self.env.update(PS5STREAM_VP9_REC=str(video), PS5STREAM_OPUS_REC=str(audio))
        return video

    def start(self, url):
        self.daemon()
        self.assertEqual(self.request("/api/config", {"output": "dash", "dash": url})[0], 200)
        self.assertEqual(self.request("/api/start", {})[0], 200)

    def check_stream(self, ingest, minimum):
        wait(lambda: len(ingest.accepted()) > minimum, 30, "segments")
        status = self.status()
        self.assertEqual((status["state"], status["source"], status["dropped"]), ("live", "file", 0), status)
        # The rate holds steady although segments arrive only every two seconds.
        rates = []
        for _ in range(4):
            time.sleep(0.7)
            rates.append(self.status()["kbps"])
        self.assertGreater(min(rates), 20, rates)
        self.assertLess(max(rates), 4 * min(rates), rates)
        self.request("/api/stop", {})
        init, segments = assemble(self, ingest.accepted())
        stream = self.dir / "out.webm"
        stream.write_bytes(init + b"".join(b for _, b in segments))
        probe = json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", stream],
                                          check=True, capture_output=True, text=True).stdout)
        self.assertEqual([(s["codec_name"]) for s in probe["streams"]], ["vp9", "opus"])
        decode = subprocess.run(["ffmpeg", "-v", "error", "-xerror", "-i", stream, "-f", "null", "-"],
                                capture_output=True, text=True)
        self.assertEqual((decode.returncode, decode.stderr), (0, ""))
        # Each segment starts with a key frame and lasts about two seconds.
        starts = []
        for _, body in segments:
            one = self.dir / "one.webm"
            one.write_bytes(init + body)
            frames = frames_of(one)
            self.assertTrue(frames[0][1])
            starts.append(frames[0][0])
        for a, b in zip(starts, starts[1:]):
            self.assertAlmostEqual(b - a, 2.002, delta=0.02)
        times = [t for t, _ in frames_of(stream)]
        self.assertLess(max(b - a for a, b in zip(times, times[1:])), 0.05)  # nothing missing, loops included

    def test_paused_recording_is_waited_for(self):
        self.prepare()
        self.env["PS5STREAM_FILE_PAUSE"] = "3,6"
        ingest = Ingest()
        self.addCleanup(ingest.close)
        self.start(ingest.base)
        wait(lambda: self.status()["state"] == "waiting", 20, "the pause to be seen")
        # What was captured before the pause has gone out without waiting for more.
        before = len(ingest.accepted())
        self.assertGreaterEqual(before, 3)
        self.assertFalse(self.status()["video"])
        wait(lambda: self.status()["state"] == "live", 20, "the stream to resume")
        wait(lambda: len(ingest.accepted()) > before + 2, 20, "more segments")
        self.request("/api/stop", {})
        init, segments = assemble(self, ingest.accepted())
        stream = self.dir / "out.webm"
        stream.write_bytes(init + b"".join(b for _, b in segments))
        times = [t for t, _ in frames_of(stream)]
        self.assertLess(max(b - a for a, b in zip(times, times[1:])), 0.05)

    def test_upload_and_repeat(self):
        self.prepare()
        ingest = Ingest()
        self.addCleanup(ingest.close)
        self.start(ingest.base)
        self.check_stream(ingest, 5)  # longer than the recording: it starts over
        log = (self.dir / "data" / "stream.log").read_text()
        self.assertNotIn(SECRET, log + self.request("/api/status")[1] + self.request("/api/config")[1])

    def test_https_and_recovery_from_errors(self):
        self.prepare()
        cert, key = self.dir / "c.pem", self.dir / "k.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-subj",
                        "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1", "-keyout", key, "-out", cert],
                       check=True, capture_output=True)
        self.env["PS5STREAM_CA_FILE"] = str(cert)
        ingest = Ingest(tls=(cert, key), statuses=[200, 500, 503, 409])
        self.addCleanup(ingest.close)
        self.start(ingest.base)
        wait(lambda: len(ingest.accepted()) > 4, 30, "segments")
        names = [(p.split("file=")[1], s) for p, _, s in ingest.requests[:6]]
        first = "media-000000001.webm"
        # The failed segment is sent again; after 409 the manifest goes first.
        self.assertEqual(names, [("dash.mpd", 200), (first, 500), (first, 503), (first, 409), ("dash.mpd", 200),
                                 (first, 200)])
        self.assertEqual(self.status()["state"], "live")

    def test_expired_address_and_bad_input(self):
        self.prepare()
        ingest = Ingest(statuses=[401])
        self.addCleanup(ingest.close)
        self.daemon()
        # The address of a DASH stream as YouTube gives it is taken as it is.
        self.assertEqual(self.request("/api/config", {
            "dash": "https://a.upload.youtube.com/dash_upload?cid=x&copy=0&file="})[0], 200)
        self.assertEqual(json.loads(self.request("/api/config")[1])["dash_host"], "a.upload.youtube.com")
        self.assertEqual(self.request("/api/config", {"dash_clear": True})[0], 200)
        for bad in ("http://example.com/dash_upload?cid=x&file=", "https://a.upload.youtube.com/dash_upload?cid=x",
                    "rtmp://a/b", "https://h/x?file=<"):
            self.assertEqual(self.request("/api/config", {"dash": bad})[0], 400, bad)
        self.assertEqual(self.request("/api/config", {"output": "dash"})[0], 200)
        self.assertEqual(self.request("/api/start", {})[0], 409)
        self.request("/api/config", {"dash": ingest.base})
        self.request("/api/start", {})
        wait(lambda: self.status()["state"] == "error", what="refusal")
        self.assertIn("401", self.status()["error"])
        time.sleep(1)
        self.assertEqual(len(ingest.requests), 1)  # no retries after 401
        self.assertEqual(self.request("/api/stop", {})[0], 200)
        shown = json.loads(self.request("/api/config")[1])
        self.assertEqual((shown["dash_host"], shown["output"]), ("127.0.0.1", "dash"))


if __name__ == "__main__":
    unittest.main()

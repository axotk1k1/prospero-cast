"""HEVC over Enhanced RTMP: the file-replaying host daemon against a local ffmpeg server."""
import json
import subprocess
import time
import unittest

from tests.test_e2e import KEY, ROOT, Base, free_port, wait

BINARY = ROOT / "build" / "prospero-cast-host-hevc"


class Hevc(Base):
    def test_enhanced_rtmp(self):
        clip = self.dir / "clip.h265"
        subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=60",
                        "-t", "3", "-c:v", "libx265", "-pix_fmt", "yuv420p", "-preset", "ultrafast", "-x265-params",
                        "bframes=0:keyint=60:min-keyint=60:repeat-headers=1:log-level=error", "-f", "hevc", clip],
                       check=True)
        self.env["PS5STREAM_HEVC_FILE"] = str(clip)
        p = subprocess.Popen([BINARY, "--data", self.dir / "data", "--port", str(self.port)],
                             env=self.env, stdout=subprocess.DEVNULL)
        self.processes.append(p)
        wait(self.try_status, what="web panel")
        port = free_port()
        server, out = self.rtmp_server(port, "hevc.flv")
        self.request("/api/config", {"output": "rtmp", "url": f"rtmp://127.0.0.1:{port}/live", "key": KEY, "preset": "720p60"})
        self.request("/api/start", {})
        wait(lambda: self.status()["state"] == "live", what="live state")
        time.sleep(5)  # longer than the clip: it starts over
        status = self.status()
        self.assertEqual((status["state"], status["source"]), ("live", "file"), status)
        self.request("/api/stop", {})
        server.wait(timeout=15)
        probe = json.loads(subprocess.run(["ffprobe", "-v", "error", "-count_frames", "-show_streams", "-of", "json",
                                           out], check=True, capture_output=True, text=True).stdout)
        video = next(s for s in probe["streams"] if s["codec_type"] == "video")
        self.assertEqual((video["codec_name"], video["width"], video["height"]), ("hevc", 1280, 720))
        self.assertGreater(int(video["nb_read_frames"]), 240)
        decode = subprocess.run(["ffmpeg", "-v", "error", "-xerror", "-i", out, "-f", "null", "-"],
                                capture_output=True, text=True)
        self.assertEqual((decode.returncode, decode.stderr), (0, ""))
        # Every picture arrives unchanged: compare with decoding the clip directly.
        def checksums(path):
            text = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:v", "-frames:v", "180",
                                   "-f", "framemd5", "-"], check=True, capture_output=True, text=True).stdout
            return [line.split(",")[-1].strip() for line in text.splitlines() if not line.startswith("#")]
        self.assertEqual(checksums(out), checksums(clip))


if __name__ == "__main__":
    unittest.main()

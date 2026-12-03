"""Runs the shared memory watcher against the simulated capture service."""
import glob
import shutil
import struct
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def records(path):
    data = Path(path).read_bytes()
    at = 0
    while at < len(data):
        magic, length, _ = struct.unpack_from("<4sIQ", data, at)
        assert magic == b"SREC"
        yield data[at + 16:at + 16 + length]
        at += 16 + length


class Watch(unittest.TestCase):
    def test_follows_new_rings_without_loss(self):
        out = ROOT / "build" / "watch-sim"
        shutil.rmtree(out, ignore_errors=True)
        (ROOT / "build").mkdir(exist_ok=True)
        binary = ROOT / "build" / "watch-sim-bin"
        subprocess.run(["cc", "-O1", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE", "-Itests/shim",
                        "-o", binary, "tests/watch_sim.c", "-lm", "-pthread"], cwd=ROOT, check=True)
        run = subprocess.run([binary], cwd=ROOT, check=True, capture_output=True, text=True, timeout=60)
        report = (out / "watch_report.txt").read_text()
        made = int(run.stdout.split("produced video ")[1].split()[0])

        [video] = glob.glob(str(out / "watch" / "*_video_111111.rec"))
        # The simulated writer met the end of its rings in each special way.
        ends = run.stdout.split("moved prefixes ")[1].split()
        self.assertTrue(all(int(ends[i]) > 0 for i in (0, 2, 5, 8)), run.stdout)
        frames = []
        for r in records(video):
            meta, _, size, _ = struct.unpack_from("<4I", r)
            self.assertEqual(len(r), 16 + meta + size)
            frames.append(struct.unpack_from("<I", r, 16 + 0x30)[0])
        # From the very first frame, in order, nothing missing.
        self.assertEqual(frames, list(range(len(frames))), report[-3000:])
        self.assertGreater(len(frames), made - 60)
        self.assertIn("RESOLUTION 1280x720 -> 1920x1080", report)
        self.assertIn("since previous key 120 frames 2.002 s", report)
        self.assertRegex(report, r"as float32x12 peaks 0\.5000 0\.2500 0\.0000")
        self.assertIn("MARK: user asked to stop", report)
        self.assertNotRegex(report, r"lost [1-9]")
        self.assertNotRegex(report, r"bad [1-9]")
        self.assertIn("writes dropped 0 failed 0", report)
        self.assertTrue(glob.glob(str(out / "watch" / "*_audio_222222.rec")))


if __name__ == "__main__":
    unittest.main()

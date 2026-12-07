"""Host tests of tools/shell_overlay/overlay_blob.c: parsing, input and layout with the real
pictures, and all six tiles against a running daemon."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tests.test_dash import Ingest, make_records
from tests.test_e2e import Base

ROOT = Path(__file__).resolve().parent.parent


def build():
    (ROOT / "build").mkdir(exist_ok=True)
    binary = ROOT / "build" / "shell-overlay-sim-bin"
    subprocess.run(
        ["cc", "-O1", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE", "-o", binary,
         "tests/shell_overlay_sim.c", "tools/shell_overlay/overlay_blob.c", "tools/shell_overlay/hud_gfx.c",
         "-lm", "-pthread"],
        cwd=ROOT, check=True,
    )
    return binary


class ShellOverlay(unittest.TestCase):
    def test_hidden_at_start_input_and_layout(self):
        binary = build()
        with tempfile.TemporaryDirectory() as assets:
            out = subprocess.run([binary, "unit", assets], capture_output=True, text=True, timeout=60)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("all checks passed", out.stdout)


@unittest.skipUnless(shutil.which("ffmpeg"), "needs ffmpeg")
class ShellOverlayAgainstDaemon(Base):
    def test_six_tiles(self):
        binary = build()
        video, audio = make_records(self.dir, 4)
        pad = self.dir / "pad"  # without a controller the host refuses /api/menu/toggle
        pad.write_text("0\n")
        self.env.update(PS5STREAM_VP9_REC=str(video), PS5STREAM_OPUS_REC=str(audio), PS5STREAM_PAD=str(pad))
        ingest = Ingest()
        self.addCleanup(ingest.close)
        self.daemon()
        self.assertEqual(self.request("/api/config", {"output": "dash", "dash": ingest.base, "privacy": "private"})[0], 200)
        out = subprocess.run([binary, "live", str(self.port)], capture_output=True, text=True, timeout=180)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertEqual(self.processes[-1].wait(10), 0, "Quit ELF ends the daemon")


if __name__ == "__main__":
    unittest.main()

"""Host unit test for tools/shell_overlay/overlay_blob.c (Mono reflection, input, UI, JSON)."""
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class ShellOverlay(unittest.TestCase):
    def test_shell_overlay_blob_host_sim(self):
        (ROOT / "build").mkdir(exist_ok=True)
        binary = ROOT / "build" / "shell-overlay-sim-bin"
        subprocess.run(
            ["cc", "-O1", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-o", binary,
             "tests/shell_overlay_sim.c", "tools/shell_overlay/overlay_blob.c"],
            cwd=ROOT, check=True,
        )
        out = subprocess.run([binary], capture_output=True, text=True, timeout=30)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn("all checks passed", out.stdout)


if __name__ == "__main__":
    unittest.main()

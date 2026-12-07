"""The console probe's code for SceShellUI: the built blob, run against a pretend Mono."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tests.test_e2e import ROOT

SDK = Path(os.environ.get("PS5_PAYLOAD_SDK", "/opt/ps5-payload-sdk"))


@unittest.skipUnless((SDK / "bin" / "prospero-clang").exists() and shutil.which("ld.lld"), "needs the PS5 SDK")
class Box(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make", "-s", "build/box.bin"], cwd=ROOT, check=True)
        cls.dir = tempfile.TemporaryDirectory()
        cls.sim = Path(cls.dir.name) / "sim"
        subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-o", cls.sim, ROOT / "tests" / "overlay_sim.c"], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def run_box(self, mode):
        out = subprocess.run([self.sim, ROOT / "build" / "box.bin", mode], check=True, capture_output=True,
                             text=True, timeout=30).stdout
        return out.splitlines()

    def test_box_is_added_and_taken_away(self):
        lines = self.run_box("ok")
        self.assertEqual(lines[-1], "stage 5 done 1 error ")
        for line in ("check reported", "find Game", "set Panel Width 800", "set Label Text ProsperoCast: overlay test",
                     "AppendChild Panel Label", "AppendChild root Panel", "RemoveChild root Panel", "free 7"):
            self.assertIn(line, lines)
        self.assertLess(lines.index("check reported"), lines.index("find Game"))
        self.assertEqual(lines[-2], "detach")

    def test_without_a_game_nothing_is_added(self):
        lines = self.run_box("no-scene")
        self.assertEqual(lines[-1], "stage 2 done 1 error no Game scene: is a game on screen?")
        self.assertFalse([line for line in lines if line.startswith("AppendChild")])

    def test_managed_exception_is_named(self):
        lines = self.run_box("throw")
        self.assertEqual(lines[-1], "stage 2 done 1 error FindContainerSceneByPath: NotOnMainThread")
        self.assertEqual(lines[-2], "detach")


if __name__ == "__main__":
    unittest.main()

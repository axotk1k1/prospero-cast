"""Runs the console's DASH source against the simulated capture service."""
import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


class Capture(unittest.TestCase):
    def test_waits_follows_and_resumes_recordings(self):
        (ROOT / "build").mkdir(exist_ok=True)
        binary = ROOT / "build" / "capture-sim-bin"
        subprocess.run(["cc", "-O1", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-D_GNU_SOURCE", "-Itests/shim", "-Isrc", "-o", binary, "tests/capture_sim.c", "-pthread"],
                       cwd=ROOT, check=True)
        out = subprocess.run([binary], cwd=ROOT, check=True, capture_output=True, text=True, timeout=60).stdout
        lines = [line.split() for line in out.splitlines()]
        packets = [(p[1], int(p[2]), int(p[3]), int(p[4]), int(p[5]), int(p[6])) for p in lines if p[0] == "packet"]
        made = next(line for line in out.splitlines() if line.startswith("produced")).replace(",", "").split()
        frames_made, sounds_made = [int(made[1]), int(made[2])], [int(made[4]), int(made[5])]
        video = [p for p in packets if p[0] == "v"]
        audio = [p for p in packets if p[0] == "a"]
        # Nothing from the left over recording, nothing from the other rings.
        self.assertEqual({p[1] for p in packets}, {1, 2}, out[-2000:])
        for number, made_frames, made_sounds in zip((1, 2), frames_made, sounds_made):
            got = [p[2] for p in video if p[1] == number]
            # Every picture from the first key frame on.
            self.assertEqual(got, list(range(got[0], got[0] + len(got))), number)
            self.assertEqual(got[0] % 30, 0)
            self.assertLess(got[0], 90)
            self.assertGreater(got[-1], made_frames - 30)
            heard = [p[2] for p in audio if p[1] == number]
            # Sound starts with the first picture, not later.
            first_picture = next(p for p in video if p[1] == number)
            first_sound = next(p for p in audio if p[1] == number)
            self.assertLess(first_sound[4] - first_picture[4], 25000, number)
            self.assertEqual(heard, list(range(heard[0], heard[0] + len(heard))), number)
            self.assertGreater(len(heard), made_sounds - 60)
        self.assertEqual((video[0][1], video[0][3]), (1, 1))
        # One timeline: in order, without the pause, and in step with each other.
        for kind in (video, audio):
            times = [p[4] for p in kind]
            steps = [b - a for a, b in zip(times, times[1:])]
            self.assertGreater(min(steps), 0)
            self.assertLess(max(steps), 60000)
        merged = [p[4] for p in packets]
        self.assertGreater(min(b - a for a, b in zip(merged, merged[1:])), -150000)
        for number in (1, 2):
            first = next(p for p in video if p[1] == number)
            sound = next(p for p in audio if p[1] == number)
            # The same source instant: sound 20 ms and pictures 16.7 ms apart.
            skew = (first[4] - first[2] * 16683) - (sound[4] - sound[2] * 20000)
            self.assertLess(abs(skew), 2000, number)
        # Packets arrive soon after they are made.
        resumed = next(p for p in video if p[1] == 2)
        self.assertLess(resumed[5], 11000000)
        self.assertIn("status 1 1 1920x1080", out)
        self.assertNotRegex(out, r"lost [1-9]|bad [1-9]")


if __name__ == "__main__":
    unittest.main()

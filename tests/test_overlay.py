"""The controller shortcut and the menu it opens (buttons read from a file on the host), the
drawn menu and its hooks (against a pretend game), the overlay page and pausing."""
import json
import shutil
import subprocess
import time
import unittest
from pathlib import Path

from tests.test_dash import Ingest, assemble, make_records
from tests.test_e2e import Base, wait

UP, RIGHT, DOWN, LEFT, L1, R1, CIRCLE, CROSS, TOUCHPAD = 0x10, 0x20, 0x40, 0x80, 0x400, 0x800, 0x2000, 0x4000, 0x100000
COMBO = L1 | R1 | TOUCHPAD  # the default
CHOICES = {"touchpad": TOUCHPAD, "right": RIGHT, "left": LEFT, "up": UP, "down": DOWN}
ROOT = Path(__file__).resolve().parent.parent


class Controller(Base):
    """A daemon whose controller is a file."""
    def start_pad(self):
        self.pad = self.dir / "pad"
        self.press(0)
        self.env["PS5STREAM_PAD"] = str(self.pad)
        self.daemon()
        self.assertEqual(self.request("/api/config", {"lang": "en"})[0], 200)

    def press(self, buttons, seconds=0.1):
        part = self.dir / "pad.new"
        part.write_text(f"{buttons:x}\n")
        part.replace(self.pad)
        time.sleep(seconds)

    def tap(self, button):
        self.press(button, 0.15)
        self.press(0, 0.15)

    def log(self):
        return (self.dir / "data" / "stream.log").read_text()

    def count(self, text):
        return self.log().count(text)

    def seen(self, text, times=1):
        wait(lambda: self.count(text) >= times, 8, text)

    def is_open(self):
        return self.count("menu opened") > self.count("menu closed by")

    def open_menu(self):
        self.press(COMBO, 2.4)
        self.press(0, 0.3)
        self.assertTrue(self.is_open())


class Shortcut(Controller):
    def setUp(self):
        super().setUp()
        self.start_pad()

    def test_hold_toggles_once(self):
        self.press(COMBO, 1.2)
        self.press(0, 0.3)
        self.assertFalse(self.is_open(), "too short")
        self.press(L1 | R1, 1.5)
        self.press(COMBO, 1.2)
        self.assertFalse(self.is_open(), "time counts only with all three")
        self.press(COMBO, 1.2)
        self.assertTrue(self.is_open())
        self.press(COMBO, 3)  # held on, and let go only in part: no second toggle
        self.press(L1, 0.3)
        self.press(COMBO, 2.4)
        self.assertTrue(self.is_open())
        self.press(0, 0.3)
        self.press(COMBO, 2.4)
        self.assertFalse(self.is_open())
        self.assertEqual(self.count("menu opened"), 1)
        self.assertEqual(self.count("menu closed by the shortcut"), 1)
        self.assertEqual(self.count("pad: game input released"), 0, "still held while the buttons are down")
        self.press(0)
        self.seen("pad: game input released")
        self.assertNotIn("browser", self.log())

    def test_choice_applies_at_once_and_is_kept(self):
        self.assertEqual((self.status()["hotkey"], self.status()["hotkey_label"]), ("touchpad", "L1+R1+Touchpad"))
        self.assertEqual(self.request("/api/config", {"overlay_hotkey": "square"})[0], 400)
        opened = False
        for name in ("right", "left", "up", "down", "touchpad"):
            self.assertEqual(self.request("/api/config", {"overlay_hotkey": name})[0], 200)
            self.assertEqual(self.status()["hotkey"], name)
            other = L1 | R1 | (LEFT if name != "left" else UP)
            self.press(other, 2.4)
            self.assertEqual(self.is_open(), opened, f"{name}: another choice does nothing")
            self.press(0, 0.2)
            self.press(L1 | R1 | CHOICES[name], 1.2)
            self.assertEqual(self.is_open(), opened, f"{name}: too short")
            self.press(L1 | R1 | CHOICES[name], 1.2)
            opened = not opened
            self.assertEqual(self.is_open(), opened, name)
            self.press(0, 0.2)
        self.assertEqual(self.request("/api/config", {"overlay_hotkey": "up"})[0], 200)
        stored = json.loads((self.dir / "data" / "config.json").read_text())
        self.assertEqual(stored["overlay_hotkey"], "up")
        self.processes[-1].kill()
        self.processes[-1].wait()
        self.daemon()
        self.assertEqual(json.loads(self.request("/api/config")[1])["overlay_hotkey"], "up")

    def test_menu_is_steered_and_closed(self):
        self.assertEqual(self.request("/api/config", {"output": "rtmp"})[0], 200)
        self.tap(CROSS)
        self.assertNotIn("again", self.log(), "closed: buttons are the game's")
        self.open_menu()
        self.seen("READY RTMP test 0:00:00 | ◀ [1/6 Go Live] ▶")
        self.tap(CROSS)
        self.seen("Go Live? × again")
        self.tap(CIRCLE)  # no
        self.assertTrue(self.is_open())
        self.tap(CROSS)
        self.tap(CROSS)  # yes; there is no key, so it says why not
        self.seen("enter and save the stream key first")
        self.assertFalse(self.is_open())
        self.open_menu()
        for _ in range(2):
            self.tap(RIGHT)
        self.seen("[3/6 Private]")
        self.assertEqual(self.count("[2/6"), 0, "only where the selection rests is shown")
        self.tap(CROSS)
        self.seen("[3/6 Unlisted]")
        self.assertEqual(json.loads(self.request("/api/config")[1])["privacy"], "unlisted")
        self.tap(RIGHT)
        self.tap(CROSS)
        self.seen("no broadcast | panel:")
        self.tap(RIGHT)
        self.tap(CROSS)
        self.seen("YouTube DASH | READY | 0.0 Mbps | drops 0")
        self.press(L1 | R1 | RIGHT, 0.3)  # shoulders down: nothing steers
        self.press(0)
        self.tap(0x80000000 | CIRCLE)  # the system holds the controller
        self.assertTrue(self.is_open())
        released = self.count("pad: game input released")
        self.press(CIRCLE, 0.4)
        self.assertFalse(self.is_open())
        self.assertEqual(self.count("pad: game input released"), released, "circle must not reach the game")
        self.press(0)
        self.seen("pad: game input released", released + 1)

    def test_quit_asks_first(self):
        self.open_menu()
        self.tap(LEFT)
        self.tap(CROSS)
        self.seen("Quit ELF? × again")
        self.tap(LEFT)  # moving away is a "no"
        self.tap(RIGHT)
        self.tap(CROSS)
        self.assertIsNone(self.processes[-1].poll())
        self.tap(CROSS)
        self.assertEqual(self.processes[-1].wait(10), 0)
        self.assertIn("unloaded", self.log())

    def test_panel_toggles_the_menu(self):
        self.assertEqual(self.request("/api/menu/toggle", {})[0], 200)
        wait(self.is_open, 8, "opened by the panel")
        self.assertIn("menu asked for by the panel", self.log())
        self.seen("[1/6 Go Live]")
        self.assertEqual(self.request("/api/menu/toggle", {})[0], 200)
        wait(lambda: not self.is_open(), 8, "closed by the panel")
        self.assertIn("menu closed by the panel", self.log())
        self.assertIn('id="menuToggle"', self.request("/")[1])

    def test_forgotten_menu_and_vanished_controller(self):
        self.open_menu()
        self.press(0, 21)
        self.assertIn("menu closed by twenty seconds without a button", self.log())
        self.pad.unlink()
        time.sleep(0.5)
        self.press(COMBO)
        wait(self.is_open, 8, "shortcut after reconnection")


@unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"), "needs ffmpeg")
class MenuStream(Controller):
    def test_live_pause_and_stop_from_the_controller(self):
        video, audio = make_records(self.dir, 4)
        self.env.update(PS5STREAM_VP9_REC=str(video), PS5STREAM_OPUS_REC=str(audio))
        ingest = Ingest()
        self.addCleanup(ingest.close)
        self.start_pad()
        self.assertEqual(self.request("/api/config", {"output": "dash", "dash": ingest.base})[0], 200)
        self.open_menu()
        self.tap(CROSS)
        self.tap(CROSS)
        wait(lambda: self.status()["state"] == "live" and len(ingest.accepted()) > 2, 30, "live")
        self.open_menu()
        self.seen("● LIVE VP9 1080p60")
        self.tap(RIGHT)
        self.tap(CROSS)
        self.tap(CROSS)
        wait(lambda: self.status()["state"] == "paused", 5, "paused")
        self.seen("[2/6 Resume Stream]")
        self.tap(CROSS)  # resuming asks nothing
        wait(lambda: self.status()["state"] == "live", 5, "resumed")
        self.tap(RIGHT)
        self.tap(CROSS)
        self.seen("visibility changes between broadcasts only")
        self.tap(LEFT)
        self.tap(LEFT)
        self.tap(CROSS)
        self.tap(CROSS)
        wait(lambda: self.status()["state"] == "idle", 30, "stopped")
        self.assertFalse(self.is_open())


class Page(Base):
    def test_served(self):
        self.daemon()
        page = self.request("/overlay")[1]
        for text in ("Prospero", 'id="combo"', "hotkey_label", 'src="/qr.js"'):
            self.assertIn(text, page)
        for text in ('src="http', 'href="http', "@import", "url(http", "pad-events"):
            self.assertNotIn(text, page)
        self.assertIn("function qrSvg", self.request("/qr.js")[1])
        panel = json.loads(self.request("/api/address")[1])["panel"]
        self.assertRegex(panel, rf"^(|http://[\d.]+:{self.port})$")
        self.assertEqual(self.request("/api/pause", {"paused": True})[0], 409)
        self.assertEqual(self.request("/api/pause", {})[0], 400)
        page = self.request("/")[1]
        self.assertIn('href="/overlay"', page)
        self.assertIn('id="hotkey"', page)
        self.assertNotIn("overlayConsole", page)
        self.assertNotIn("L1+R1+◀", page + self.request("/overlay")[1])
        cfg = json.loads(self.request("/api/config")[1])
        self.assertNotIn("pad_hook", cfg)
        self.assertNotIn("video_hook", cfg)
        code, hud_raw = self.request("/api/hud/state")
        self.assertEqual(code, 200)
        hud = json.loads(hud_raw)
        for key in ("state", "elapsed_sec", "resolution_fps", "bitrate_mbps", "drops", "visibility", "watch_url",
                    "vp9_active", "opus_active", "hotkey_mask", "error", "output", "format", "hotkey",
                    "hotkey_label", "panel", "fps", "queued", "queue", "backlog", "audio_backlog", "toggle_seq"):
            self.assertIn(key, hud, key)
        self.assertEqual((hud["state"], hud["visibility"], hud["resolution_fps"], hud["format"]),
                         ("READY", "private", "1080p60", "VP9 1080p60"))
        self.assertEqual(hud["toggle_seq"], 0, "nothing has asked for the menu")
        self.assertEqual(hud["hotkey"], "touchpad")
        self.assertEqual(hud["hotkey_mask"], COMBO)
        for path in ("/api/stream/stop", "/api/stop"):
            self.assertEqual(self.request(path, {})[0], 200, path)
        self.assertEqual(self.request("/api/config", {"output": "rtmp"})[0], 200)
        code, answer = self.request("/api/stream/start", {})  # no key: refused, not unknown
        self.assertEqual(code, 409)
        self.assertIn("stream key", answer)
        for privacy in ("unlisted", "public", "private"):
            self.assertEqual(self.request("/api/config", {"privacy": privacy})[0], 200)
            self.assertEqual(json.loads(self.request("/api/hud/state")[1])["visibility"], privacy)
        self.assertEqual(self.request("/api/overlay/open", {})[0], 404)
        self.assertEqual(self.request("/api/menu/toggle", {})[0], 409, "no controller thread without a controller")
        for source in (ROOT / "src").glob("*.c"):
            text = source.read_text(errors="replace")
            self.assertNotIn("LaunchWebBrowser", text, source.name)
            self.assertNotIn("pad_hook", text, source.name)
            self.assertNotIn("video_overlay", text, source.name)


@unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"), "needs ffmpeg")
class Pause(Base):
    def test_pause_leaves_no_hole(self):
        video, audio = make_records(self.dir, 4)
        self.env.update(PS5STREAM_VP9_REC=str(video), PS5STREAM_OPUS_REC=str(audio))
        ingest = Ingest()
        self.addCleanup(ingest.close)
        self.daemon()
        self.assertEqual(self.request("/api/config", {"output": "dash", "dash": ingest.base})[0], 200)
        self.assertEqual(self.request("/api/start", {})[0], 200)
        wait(lambda: len(ingest.accepted()) > 2, 30, "segments")
        self.assertEqual(self.request("/api/pause", {"paused": True})[0], 200)
        self.assertEqual(self.status()["state"], "paused")
        time.sleep(1.5)
        sent = len(ingest.requests)
        time.sleep(5)
        self.assertEqual(len(ingest.requests), sent)
        self.assertEqual(self.request("/api/pause", {"paused": False})[0], 200)
        wait(lambda: len(ingest.accepted()) > sent + 2, 30, "segments after the pause")
        self.assertEqual(self.status()["state"], "live")
        self.assertEqual(self.request("/api/stop", {})[0], 200)
        init, segments = assemble(self, ingest.accepted())
        whole = self.dir / "whole.webm"
        whole.write_bytes(init + b"".join(body for _, body in segments))
        times = [float(x) for x in subprocess.run(
            ["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries", "packet=pts_time", "-of", "csv=p=0",
             whole], check=True, capture_output=True, text=True).stdout.replace(",", "").split()]
        steps = [b - a for a, b in zip(times, times[1:])]
        self.assertGreater(min(steps), 0)
        self.assertLess(max(steps), 0.1, "the pause of six seconds is cut out")


if __name__ == "__main__":
    unittest.main()

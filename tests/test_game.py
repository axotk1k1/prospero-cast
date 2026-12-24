"""The panel names the game that is running and the console's system software, and the
broadcast title follows the game."""
import json
import unittest

from tests.test_e2e import Base


class Game(Base):
    def test_game_and_firmware_in_status(self):
        self.env["PS5STREAM_GAME"] = "Days Gone"
        self.env["PS5STREAM_FIRMWARE"] = "12.40"
        self.daemon()
        status = self.status()
        self.assertEqual(status["firmware"], "12.40")
        self.assertEqual(status["game"], "Days Gone")
        self.assertEqual(status["auto_title"], "Days Gone Streaming Gameplay")
        config = json.loads(self.request("/api/config")[1])
        self.assertTrue(config["title_auto"], "on by default")

    def test_written_title_is_used_without_a_game_or_when_off(self):
        self.env.pop("PS5STREAM_GAME", None)
        self.daemon()
        self.assertEqual(self.request("/api/config", {"title": "My own"})[0], 200)
        self.assertEqual(self.status()["auto_title"], "My own")
        self.assertEqual(self.status()["game"], "")

    def test_switching_off_and_long_names(self):
        self.env["PS5STREAM_GAME"] = "Ж" * 150
        self.daemon()
        title = self.status()["auto_title"]
        self.assertLessEqual(len(title), 100)
        self.assertTrue(title.endswith(" Streaming Gameplay"))
        self.assertEqual(self.request("/api/config", {"title_auto": False, "title": "Fixed"})[0], 200)
        self.assertEqual(self.status()["auto_title"], "Fixed")
        self.assertFalse(json.loads(self.request("/api/config")[1])["title_auto"])
        self.assertEqual(self.request("/api/config", {"title_auto": "maybe"})[0], 200, "any other text means off")


if __name__ == "__main__":
    unittest.main()

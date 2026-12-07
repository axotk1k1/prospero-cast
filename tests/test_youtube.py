"""Account linking and automatic broadcasts, against a stand-in for Google."""
import base64
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import threading
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from tests.test_dash import Ingest, make_records
from tests.test_e2e import ROOT, Base, wait

SECRETS = ("client-SECRET-x", "refresh-SECRET-y", "access-SECRET-z", "device-SECRET-w", "unit-test-cid")


class Google:
    def __init__(self, ingest):
        self.ingest, self.calls = ingest, []
        self.pending, self.streams, self.broadcasts = 2, {}, {}
        self.made, self.page = [], 25
        self.device_error = self.refresh_error = None
        self.reject_token_once = False
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def answer(self, status, body):
                data = json.dumps(body, ensure_ascii=False, indent=1).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Transfer-Encoding", "chunked")  # as Google does
                self.end_headers()
                for at in range(0, len(data), 50):
                    part = data[at:at + 50]
                    self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
                self.wfile.write(b"0\r\n\r\n")
                self.close_connection = True

            def handle_any(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
                url = urllib.parse.urlparse(self.path)
                query = dict(urllib.parse.parse_qsl(url.query))
                form = dict(urllib.parse.parse_qsl(body)) if url.path in ("/token", "/device/code", "/revoke") else {}
                outer.calls.append((self.command, url.path, query, form or body, self.headers.get("Authorization")))
                self.answer(*outer.reply(self.command, url.path, query, form, body, self.headers))

            do_GET = do_POST = handle_any

            def log_message(self, *a):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.base = f"http://127.0.0.1:{self.server.server_address[1]}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def reply(self, method, path, query, form, body, headers):
        tokens = {"access_token": SECRETS[2], "expires_in": 3599, "token_type": "Bearer"}
        if path == "/device/code":
            assert form == {"client_id": "id.example", "scope": "https://www.googleapis.com/auth/youtube"}, form
            return 200, {"device_code": SECRETS[3], "user_code": "ABCD-EFGH", "interval": 1, "expires_in": 600,
                         "verification_url": "https://www.google.com/device"}
        if path == "/token":
            assert form["client_secret"] == SECRETS[0]
            grant = form["grant_type"]
            if grant == "refresh_token":
                if self.refresh_error:
                    return 400, {"error": self.refresh_error}
                assert form["refresh_token"] == SECRETS[1]
                return 200, tokens
            if grant == "authorization_code":
                digest = base64.urlsafe_b64encode(hashlib.sha256(form["code_verifier"].encode()).digest())
                assert digest.rstrip(b"=").decode() == self.challenge and form["code"] == "4/the code"
                return 200, dict(tokens, refresh_token=SECRETS[1])
            assert grant == "urn:ietf:params:oauth:grant-type:device_code" and form["device_code"] == SECRETS[3]
            if self.device_error:
                return 403, {"error": self.device_error}
            if self.pending:
                self.pending -= 1
                return 428, {"error": "authorization_pending", "error_description": "Precondition Required"}
            return 200, dict(tokens, refresh_token=SECRETS[1])
        if path == "/revoke":
            return 200, {}
        if headers.get("Authorization") != "Bearer " + SECRETS[2] or self.reject_token_once:
            self.reject_token_once = False
            return 401, {"error": {"code": 401, "message": "bad token", "errors": [{"reason": "authError"}]}}
        api = path.removeprefix("/youtube/v3/")
        if api == "channels":
            return 200, {"pageInfo": {"x": [1, {"y": "}"}]}, "items": [{"snippet": {"title": "Мой \"канал\""}}]}
        if api == "liveStreams":
            if method == "POST":
                sent = json.loads(body)
                self.made.append(sent)
                number = f"stream-{len(self.made)}"
                self.streams[number] = self.stream(number, "dash", sent["cdn"]["resolution"])
                return 200, self.streams[number]
            if "id" in query:
                return 200, {"items": [self.streams[query["id"]]] if query["id"] in self.streams else []}
            assert query["mine"] == "true" and query["part"] == "cdn", query
            items, at = list(self.streams.values()), int(query.get("pageToken", "0"))
            answer = {"items": items[at:at + self.page]}
            if at + self.page < len(items):
                answer["nextPageToken"] = str(at + self.page)
            return 200, answer
        if api == "liveBroadcasts":
            number = f"bc-{len(self.broadcasts) + 1}"
            self.broadcasts[number] = {"sent": json.loads(body), "bound": None, "ended": False}
            return 200, {"id": number}
        if api == "liveBroadcasts/bind":
            self.broadcasts[query["id"]]["bound"] = query["streamId"]
            return 200, {"id": query["id"]}
        if api == "liveBroadcasts/transition":
            assert query["broadcastStatus"] == "complete"
            self.broadcasts[query["id"]]["ended"] = True
            return 200, {"id": query["id"]}
        return 404, {}

    def stream(self, number, kind, resolution="1080p"):
        """A liveStream resource. Only a DASH address leads to the test's ingest."""
        address = self.ingest.base if kind == "dash" else "rtmp://a.rtmp.youtube.com/live2"
        return {"id": number, "cdn": {"ingestionType": kind, "resolution": resolution, "frameRate": "60fps",
                                      "ingestionInfo": {"ingestionAddress": address, "streamName": SECRETS[4]}}}

    def close(self):
        self.server.shutdown()
        self.server.server_close()


class YouTube(Base):
    def setUp(self):
        super().setUp()
        self.ingest = Ingest()
        self.google = Google(self.ingest)
        self.addCleanup(self.ingest.close)
        self.addCleanup(self.google.close)
        video, audio = make_records(self.dir, 5)
        self.env.update(PS5STREAM_VP9_REC=str(video), PS5STREAM_OPUS_REC=str(audio),
                        PS5STREAM_GOOGLE_BASE=self.google.base)
        self.shown = []

    def youtube(self):
        text = self.request("/api/youtube")[1]
        self.shown.append(text)
        return json.loads(text)

    def act(self, action, body=None):
        code, text = self.request("/api/youtube/" + action, body or {})
        self.shown.append(text)
        return code, json.loads(text)

    def set_client(self):
        self.assertEqual(self.act("client", {"client_id": "id.example", "client_secret": SECRETS[0]})[0], 200)

    def link(self):
        self.set_client()
        self.assertEqual(self.act("link")[0], 200)
        return wait(lambda: (y := self.youtube())["linked"] and y["channel"] and y, what="link")

    def no_secrets_shown(self):
        shown = "".join(self.shown) + self.request("/api/config")[1] + self.request("/api/status")[1]
        shown += (self.dir / "data" / "stream.log").read_text()
        for secret in SECRETS:
            self.assertNotIn(secret, shown)

    def test_device_link_broadcast_and_complete(self):
        daemon = self.daemon()
        self.assertEqual(self.youtube()["linked"], False)
        self.assertEqual(self.act("link")[0], 409)  # no client yet
        self.assertEqual(self.request("/api/config", {"output": "dash", "title": "Вечерний стрим",
                                                      "description": "Первая строка\n\"вторая\"",
                                                      "privacy": "unlisted"})[0], 200)
        self.assertEqual(self.request("/api/start", {})[0], 409)  # neither address nor account
        self.set_client()
        self.act("link")
        pending = self.youtube()
        self.assertEqual((pending["user_code"], pending["verification_url"]),
                         ("ABCD-EFGH", "https://www.google.com/device"))
        linked = wait(lambda: (y := self.youtube())["linked"] and y["channel"] and y, what="link")
        self.assertEqual((linked["channel"], linked["user_code"], linked["error"]), ('Мой "канал"', "", ""))
        auth = self.dir / "data" / "youtube_auth.json"
        self.assertEqual(stat.S_IMODE(auth.stat().st_mode), 0o600)
        self.assertIn(SECRETS[1], auth.read_text())

        for round_number in (1, 2):
            if round_number == 2:  # settings and link survive a restart; a stale token is renewed
                daemon.kill()
                daemon.wait()
                self.daemon()
                self.assertEqual(self.youtube()["channel"], 'Мой "канал"')
            before = len(self.ingest.accepted())
            self.assertEqual(self.request("/api/start", {})[0], 200)
            wait(lambda: self.status()["state"] == "live", 30, "live")
            name = f"bc-{round_number}"
            self.assertEqual(self.youtube()["broadcast"], name)
            wait(lambda: len(self.ingest.accepted()) >= before + 3, 30, "segments")
            self.assertFalse(self.google.broadcasts[name]["ended"])
            self.request("/api/stop", {})
            made = self.google.broadcasts[name]
            self.assertEqual((made["bound"], made["ended"]), ("stream-1", True))
            self.assertEqual(made["sent"]["snippet"]["title"], "Вечерний стрим")
            self.assertEqual(made["sent"]["snippet"]["description"], "Первая строка\n\"вторая\"")
            # A paused recording must not end the broadcast.
            self.assertFalse(made["sent"]["contentDetails"]["enableAutoStop"])
            self.assertEqual(made["sent"]["status"], {"privacyStatus": "unlisted", "selfDeclaredMadeForKids": False})
            self.assertEqual(self.youtube()["broadcast"], "")
        created = [c for c in self.google.calls if c[:2] == ("POST", "/youtube/v3/liveStreams")]
        self.assertEqual(len(created), 1)  # the stream is reused
        # The token is renewed before each broadcast.
        calls = [(c[1], c[3].get("grant_type") if isinstance(c[3], dict) else None) for c in self.google.calls]
        self.assertGreaterEqual(calls.count(("/token", "refresh_token")), 2)
        self.no_secrets_shown()
        self.assertEqual(self.act("unlink")[0], 200)
        self.assertFalse(self.youtube()["linked"])
        self.assertNotIn(SECRETS[1], auth.read_text())
        self.assertIn(("POST", "/revoke"), [c[:2] for c in self.google.calls])

    def test_expired_link_and_refusals(self):
        self.daemon()
        self.google.device_error = "access_denied"
        self.set_client()
        self.act("link")
        wait(lambda: "refused" in self.youtube()["error"], what="refusal")
        self.google.device_error = None
        self.google.reject_token_once = True  # a 401 renews the token and repeats
        self.link()
        self.google.refresh_error = "invalid_grant"
        self.request("/api/config", {"output": "dash"})
        self.request("/api/start", {})
        wait(lambda: self.status()["state"] == "error", what="failure")
        self.assertIn("link again", self.status()["error"])
        self.assertFalse(self.youtube()["linked"])
        self.assertEqual(self.google.broadcasts, {})
        self.no_secrets_shown()

    def test_browser_redirect(self):
        self.daemon()
        self.set_client()
        self.assertEqual(self.act("redirect")[0], 200)
        consent = urllib.parse.urlparse(self.youtube()["consent_url"])
        q = dict(urllib.parse.parse_qsl(consent.query))
        back = f"http://127.0.0.1:{self.port}/api/oauth/callback"
        self.assertEqual((q["redirect_uri"], q["scope"], q["access_type"], q["code_challenge_method"]),
                         (back, "https://www.googleapis.com/auth/youtube", "offline", "S256"))
        self.google.challenge = q["code_challenge"]
        self.assertEqual(self.request("/api/oauth/callback?state=forged&code=x")[0], 400)
        answer = urllib.parse.urlencode({"state": q["state"], "code": "4/the code", "scope": "x" * 300})
        self.assertEqual(self.request("/api/oauth/callback?" + answer)[0], 200)
        self.assertTrue(self.youtube()["linked"])
        self.assertEqual(self.request("/api/oauth/callback?" + answer)[0], 400)  # once only
        # The same address pasted into the panel, as from a phone.
        self.act("unlink")
        self.act("redirect")
        q = dict(urllib.parse.parse_qsl(urllib.parse.urlparse(self.youtube()["consent_url"]).query))
        self.google.challenge = q["code_challenge"]
        address = back + "?" + urllib.parse.urlencode({"state": q["state"], "code": "4/the code"})
        self.assertEqual(self.act("code", {"address": address})[0], 200)
        self.assertTrue(self.youtube()["linked"])
        self.no_secrets_shown()


class StreamKey(YouTube):
    """Which of the account's stream keys the DASH upload goes to."""
    test_device_link_broadcast_and_complete = test_expired_link_and_refusals = test_browser_redirect = None

    def saved_account(self, stream_id):
        """Starts the daemon with an account saved by an earlier run."""
        data = self.dir / "data"
        data.mkdir(exist_ok=True)
        (data / "youtube_auth.json").write_text(json.dumps(
            {"client_id": "id.example", "client_secret": SECRETS[0], "refresh_token": SECRETS[1],
             "access_token": "", "expires_at": 0, "channel": "c", "stream_id": stream_id}))
        self.daemon()
        self.assertEqual(self.request("/api/config", {"output": "dash", "key": "rtmp-key-never-used"})[0], 200)

    def broadcast(self):
        number = f"bc-{len(self.google.broadcasts) + 1}"
        before = len(self.ingest.accepted())
        self.assertEqual(self.request("/api/start", {})[0], 200)
        wait(lambda: len(self.ingest.accepted()) >= before + 2, 30, "segments")
        self.request("/api/stop", {})
        # Names are appended to the address as YouTube gave it: one cid, from the stream.
        for path, _, _ in self.ingest.requests:
            self.assertEqual((path.count("cid="), path.split("file=")[0]),
                             (1, f"/dash_upload?cid={SECRETS[4]}&copy=0&"))
        return self.google.broadcasts[number]["bound"]

    def kept(self):
        stored = json.loads((self.dir / "data" / "youtube_auth.json").read_text())
        return stored["stream_id"], stored["stream_type"]

    def test_rtmp_key_gives_way_to_a_dash_one_of_the_account(self):
        self.google.page = 1  # the list has to be followed page by page
        self.google.streams = {"old": self.google.stream("old", "rtmp"),
                               "hls": self.google.stream("hls", "hls"),
                               "small": self.google.stream("small", "dash", "480p"),
                               "obs": self.google.stream("obs", "dash", "720p")}
        self.saved_account("old")
        y = self.youtube()
        self.assertEqual((y["stream_saved"], y["stream_type"]), (True, ""))  # not asked yet
        self.assertEqual(self.act("stream-check")[0], 200)
        self.assertEqual(self.youtube()["stream_type"], "rtmp")
        self.assertEqual(self.broadcast(), "obs")
        self.assertEqual((self.google.made, self.kept()), ([], ("obs", "dash")))
        self.assertEqual(self.youtube()["stream_type"], "dash")
        self.no_secrets_shown()

    def test_rtmp_key_without_a_dash_one_makes_it(self):
        self.google.streams = {"old": self.google.stream("old", "rtmp")}
        self.saved_account("old")
        self.assertEqual(self.broadcast(), "stream-1")
        self.assertEqual(self.google.made, [{
            "snippet": {"title": "PS5 DASH 720p60"},
            "cdn": {"ingestionType": "dash", "resolution": "720p", "frameRate": "60fps"},
            "contentDetails": {"isReusable": True}}])
        self.assertEqual(self.kept(), ("stream-1", "dash"))

    def test_resolution_follows_the_captured_picture(self):
        full = self.dir / "full"
        full.mkdir()
        video, audio = make_records(full, 5, declared=(1920, 1080))
        self.env.update(PS5STREAM_VP9_REC=str(video), PS5STREAM_OPUS_REC=str(audio))
        self.saved_account("")
        self.assertEqual(self.broadcast(), "stream-1")
        self.assertEqual(self.google.made[0]["cdn"],
                         {"ingestionType": "dash", "resolution": "1080p", "frameRate": "60fps"})

    def test_new_key_from_the_panel(self):
        self.google.streams = {"obs": self.google.stream("obs", "dash")}
        self.saved_account("obs")
        self.assertEqual(self.act("stream-new")[0], 200)
        self.assertEqual(self.google.made[0]["cdn"],
                         {"ingestionType": "dash", "resolution": "1080p", "frameRate": "60fps"})
        self.assertEqual(self.kept(), ("stream-1", "dash"))
        self.assertIn("obs", self.google.streams)  # nothing is deleted on the account
        del self.google.streams["stream-1"]  # removed in YouTube Studio
        self.assertEqual(self.act("stream-check")[0], 200)
        y = self.youtube()
        self.assertEqual((y["stream_saved"], y["stream_type"]), (False, ""))
        self.act("unlink")
        for action in ("stream-check", "stream-new"):
            self.assertEqual(self.act(action)[0], 409, action)
        self.assertEqual(len(self.google.made), 1)
        self.no_secrets_shown()


class Import(YouTube):
    """Client files from Google Cloud and saved accounts, brought in through the panel."""
    test_device_link_broadcast_and_complete = test_expired_link_and_refusals = test_browser_redirect = None

    def upload(self, content):
        text = content if isinstance(content, str) else json.dumps(content, indent=2)
        request = urllib.request.Request(f"http://127.0.0.1:{self.port}/api/youtube/import", text.encode(),
                                         {"X-PS5Stream": "1"})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                code, answer = response.status, response.read().decode()
        except urllib.error.HTTPError as error:
            code, answer = error.code, error.read().decode()
        self.shown.append(answer)
        return code, json.loads(answer)

    def stored(self):
        auth = self.dir / "data" / "youtube_auth.json"
        self.assertEqual(stat.S_IMODE(auth.stat().st_mode), 0o600)
        self.assertEqual(list(auth.parent.glob("*.part")), [])
        return json.loads(auth.read_text())

    def test_client_files(self):
        self.daemon()
        for kind in ("installed", "web"):
            code, answer = self.upload({kind: {"client_id": "id.example", "client_secret": SECRETS[0],
                                               "redirect_uris": ["http://localhost"], "project_id": "p"}})
            self.assertEqual((code, answer["kind"], answer["linked"]), (200, kind, False), answer)
            self.assertTrue(answer["saved"].endswith("youtube_auth.json"))
            self.assertEqual(self.stored()["client_id"], "id.example")
        self.assertTrue(self.youtube()["client_set"])
        for bad in ("not json", "{}", {"installed": {"client_id": "only"}}, {"installed": {"client_id": "a b", "client_secret": "c"}}):
            self.assertEqual(self.upload(bad)[0], 409, bad)
        self.assertEqual(self.stored()["client_id"], "id.example")
        self.no_secrets_shown()

    def test_saved_account_survives_restarts(self):
        daemon = self.daemon()
        saved = {"client_id": "id.example", "client_secret": SECRETS[0], "refresh_token": SECRETS[1],
                 "access_token": "stale", "expires_at": 1, "channel": "old", "stream_id": ""}
        code, answer = self.upload(saved)
        self.assertEqual((code, answer["linked"], answer["warning"]), (200, True, ""), answer)
        self.assertEqual(self.youtube()["channel"], 'Мой "канал"')
        # The same client again, without tokens, keeps the link.
        client = {"installed": {"client_id": "id.example", "client_secret": SECRETS[0]}}
        self.assertTrue(self.upload(client)[1]["linked"])
        daemon.kill()
        daemon.wait()
        self.daemon()
        y = self.youtube()
        self.assertEqual((y["linked"], y["client_set"], y["channel"]), (True, True, 'Мой "канал"'))
        self.google.refresh_error = "invalid_grant"
        code, answer = self.upload(saved)
        self.assertEqual(code, 409)
        self.assertIn("revoked", answer["error"])
        self.assertEqual((self.youtube()["linked"], self.youtube()["client_set"]), (False, True))
        self.no_secrets_shown()

    @unittest.skipIf(os.geteuid() == 0, "root may write anywhere")
    def test_write_failure_is_explained(self):
        self.daemon()
        data = self.dir / "data"
        data.chmod(0o500)
        self.addCleanup(data.chmod, 0o700)
        code, answer = self.act("client", {"client_id": "id.example", "client_secret": SECRETS[0]})
        self.assertEqual(code, 409)
        self.assertIn("youtube_auth.json: Permission denied", answer["error"])
        self.assertIn("Permission denied", self.youtube()["save_error"])
        code, text = self.request("/api/config", {"title": "x"})
        self.assertEqual(code, 400)
        self.assertIn("config.json: Permission denied", json.loads(text)["error"])
        data.chmod(0o700)
        self.assertEqual(self.act("client", {"client_id": "id.example", "client_secret": SECRETS[0]})[0], 200)
        self.assertEqual(self.youtube()["save_error"], "")


@unittest.skipUnless(shutil.which("node") and shutil.which("zbarimg"), "needs node and zbarimg")
class QrCode(Base):
    def test_panel_codes_scan(self):
        code = (ROOT / "src" / "qr.js").read_text()
        for text in ("https://www.google.com/device", "https://google.com/x", "a" * 17, "b" * 106):
            script = code + """
const m=qrMatrix(process.argv[1]),n=m.length+8,s=6,w=n*s;
let out=`P5 ${w} ${w} 255\\n`;const px=Buffer.alloc(w*w,255);
m.forEach((r,y)=>r.forEach((v,x)=>{if(v)for(let i=0;i<s;i++)px.fill(0,((y+4)*s+i)*w+(x+4)*s,((y+4)*s+i)*w+(x+5)*s)}));
process.stdout.write(Buffer.concat([Buffer.from(out),px]));"""
            image = self.dir / "qr.pgm"
            image.write_bytes(subprocess.run(["node", "-e", script, "--", text], check=True,
                                             capture_output=True).stdout)
            found = subprocess.run(["zbarimg", "-q", "--raw", image], check=True, capture_output=True, text=True)
            self.assertEqual(found.stdout.strip(), text)


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Creates a YouTube live broadcast with DASH ingestion and saves its ingestion URL.

usage: python3 tools/youtube_dash.py CLIENT_SECRET.json [--out FILE] [--privacy private|unlisted]

CLIENT_SECRET.json is an OAuth client of type "Desktop app" from your own Google Cloud
project with the YouTube Data API v3 enabled. The script asks for consent in the browser,
creates a reusable 1080p60 DASH stream and a broadcast that starts and stops with it,
then shows the stream's health until Ctrl-C. The token is kept in memory only.
The ingestion URL is as secret as a stream key."""
import argparse
import base64
import datetime
import hashlib
import http.server
import json
import os
import secrets
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import webbrowser

API = "https://www.googleapis.com/youtube/v3/"
SCOPE = "https://www.googleapis.com/auth/youtube"


def call(url, token=None, body=None, form=None):
    headers = {}
    data = None
    if token:
        headers["Authorization"] = "Bearer " + token
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode()
    if form is not None:
        data = urllib.parse.urlencode(form).encode()
    method = "POST" if data is not None or "/bind?" in url else "GET"
    request = urllib.request.Request(url, data=data if data is not None or method == "GET" else b"",
                                     headers=headers, method=method)
    try:
        with urllib.request.urlopen(request, timeout=30) as response:
            return json.load(response)
    except urllib.error.HTTPError as error:
        sys.exit(f"Google answered HTTP {error.code}:\n{error.read().decode(errors='replace')[:2000]}")


def authorize(client):
    """The loopback flow with PKCE for installed applications."""
    verifier = secrets.token_urlsafe(64)
    challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).rstrip(b"=").decode()
    state = secrets.token_urlsafe(16)
    answer = {}

    class Redirect(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            query = dict(urllib.parse.parse_qsl(urllib.parse.urlparse(self.path).query))
            if query.get("state") == state:
                answer.update(query)
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.end_headers()
            self.wfile.write("Done, return to the terminal.".encode())

        def log_message(self, *args):
            pass

    server = http.server.HTTPServer(("127.0.0.1", 0), Redirect)
    redirect = f"http://127.0.0.1:{server.server_port}"
    url = client["auth_uri"] + "?" + urllib.parse.urlencode({
        "client_id": client["client_id"], "redirect_uri": redirect, "response_type": "code", "scope": SCOPE,
        "state": state, "code_challenge": challenge, "code_challenge_method": "S256"})
    print("Open this address if the browser does not open by itself:\n" + url)
    webbrowser.open(url)
    while not answer:
        server.handle_request()
    server.server_close()
    if "code" not in answer:
        sys.exit("consent refused: " + answer.get("error", "unknown reason"))
    return call(client["token_uri"], form={
        "client_id": client["client_id"], "client_secret": client["client_secret"], "code": answer["code"],
        "code_verifier": verifier, "grant_type": "authorization_code", "redirect_uri": redirect})["access_token"]


def create(token, privacy):
    stream = call(API + "liveStreams?part=snippet,cdn,contentDetails", token, body={
        "snippet": {"title": "PS5 DASH 1080p60"},
        "cdn": {"ingestionType": "dash", "resolution": "1080p", "frameRate": "60fps"},
        "contentDetails": {"isReusable": True}})
    start = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    broadcast = call(API + "liveBroadcasts?part=snippet,status,contentDetails", token, body={
        "snippet": {"title": "PS5 DASH test", "scheduledStartTime": start},
        "status": {"privacyStatus": privacy, "selfDeclaredMadeForKids": False},
        "contentDetails": {"enableAutoStart": True, "enableAutoStop": True}})
    call(API + "liveBroadcasts/bind?" + urllib.parse.urlencode(
        {"id": broadcast["id"], "streamId": stream["id"], "part": "id,contentDetails"}), token)
    return stream, broadcast["id"]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("client_secret")
    parser.add_argument("--out", default="dump_work/youtube_dash_url.txt")
    parser.add_argument("--privacy", choices=["private", "unlisted"], default="private")
    args = parser.parse_args()
    with open(args.client_secret) as f:
        client = json.load(f)["installed"]
    # Opened first, so that a bad path does not leave a stream whose address is lost.
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    descriptor = os.open(args.out, os.O_WRONLY | os.O_CREAT, 0o600)
    token = authorize(client)
    stream, broadcast = create(token, args.privacy)
    address = stream["cdn"]["ingestionInfo"]["ingestionAddress"]
    os.ftruncate(descriptor, 0)
    os.write(descriptor, (address + "\n").encode())
    os.close(descriptor)
    print(f"\nIngestion URL saved to {args.out} (keep it secret; paste it into the panel).")
    if not address.endswith(("=", "/")):
        print("Note: the address does not end with '=' or '/', which the panel expects. Report this.")
    print(f"Watch page: https://studio.youtube.com/video/{broadcast}/livestreaming")
    print("Stream health (Ctrl-C to leave):")
    try:
        while True:
            s = call(API + "liveStreams?part=status&id=" + stream["id"], token)["items"][0]["status"]
            b = call(API + "liveBroadcasts?part=status&id=" + broadcast, token)["items"][0]["status"]
            health = s.get("healthStatus", {})
            issues = "; ".join(i.get("description", i.get("type", "")) for i in health.get("configurationIssues", []))
            print(f"  stream {s['streamStatus']}, health {health.get('status', '?')}, "
                  f"broadcast {b['lifeCycleStatus']} {issues}")
            time.sleep(10)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()

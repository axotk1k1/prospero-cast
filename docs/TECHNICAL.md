# ProsperoCast: technical notes

## How it works

- **Capture.** The VP9 video and Opus sound that the PS5 makes for a manual WebM clip are read from
  `SceAvCapture`'s shared memory and uploaded over YouTube's DASH ingestion, without re-encoding. Service
  memory is only read. The offsets are those of firmware 12.40.
- **Web panel** on port 8083, self-contained (no external scripts, fonts or images). `/overlay` is a
  full-screen control page.
- **Controller menu.** A thread of the payload reads the pad; the menu is shown as notifications.
- **No drawn in-game overlay.** 0.1.0 injected a blob into SceShellUI and patched the native code of
  `PUI.Application.Update`. The patch was seen by other PUI programs too (the code pages are evidently
  shared): `SceCdlgApp`, started with GTA V, jumped to the hook's address, which exists only in
  SceShellUI, and crashed. Do not patch code of system libraries. `tools/shell_overlay` is kept for
  research and its host tests; it is not part of the payload, and `make overlay` must not be run.
- **Stream key.** The upload goes only to a YouTube stream of ingestion type **DASH**; the saved one is
  used while it fits the picture, otherwise another is taken or made. An own DASH ingestion URL can be set
  instead of a linked account. The RTMP/RTMPS mode sends a **test signal only**.
- **Fallback sign-in (PKCE)** needs a *Desktop app* or *Web application* client and returns to
  `http://127.0.0.1:8083/api/oauth/callback`.

## Data and security

Data is kept in `/data/ps5-stream/`: `config.json` (stream key and ingestion URL in clear text),
`youtube_auth.json` (client secret and tokens), `stream.log`. The panel has no password and uses plain
HTTP: anyone on the network can control the stream and the linked account.

## Status

| What | State |
|---|---|
| Capture, automatic broadcast, DASH to YouTube from a PS5 12.40 | works (short live tests) |
| Account linking on the console | works |
| Drawn in-game overlay | removed: crashed other programs |
| 0.1.1 on a console | **not yet checked** |
| Long sessions, the 60 minute limit, pause and a new recording | simulation only |
| Effect on game performance | not measured |
| RTMP / RTMPS test signal | Linux, against a local ffmpeg server |

## Build

```bash
make                          # prospero-cast.elf and the research tools (PS5_PAYLOAD_SDK with OpenSSL)
make check                    # strings audit of the ELFs: no private IPs or stream keys
make test                     # tests on Linux (python3, ffmpeg, openssl; node and zbar for the QR test)
make deploy PS5_HOST=<PS5 IP> # send to an ELF loader on port 9021
make host                     # the daemon for Linux: build/prospero-cast-host --data build/data --port 8083
```

The PS5 build embeds the SDK's CA bundle. The Linux build uses the system trust store
(`PS5STREAM_CA_FILE` overrides it) and replays records saved from a console instead of capturing:
`PS5STREAM_VP9_REC=… PS5STREAM_OPUS_REC=…`. `tools/shell_overlay/gen_font.py` (needs Pillow and Inter)
regenerates the committed glyph headers.

`tools/` and the targets `shm-watch`, `shm-dump` and `dump` are research tools. Their output holds game
picture and sound or system modules: keep it private and never commit it.

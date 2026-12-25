# ProsperoCast: technical notes

## How it works

- **Capture.** The VP9 video and Opus sound that the PS5 makes for a manual WebM clip are read from
  `SceAvCapture`'s shared memory and uploaded over YouTube's DASH ingestion, without re-encoding. Service
  memory is only read. No firmware is refused; the offsets were measured on 12.40 and the capture may
  not find its rings on another one.
- **Web panel** on port 8083, self-contained (no external scripts, fonts or images). `/overlay` is a
  full-screen control page.
- **In-game menu.** A small position-independent blob is injected into **SceShellUI** and hooks
  `Sce.Vsh.ShellUI.AppMain.MainTask.OnUpdate` there. Never hook a library that other programs load: the
  0.1.0 hook on `PUI.Application.Update` was seen by them and `SceCdlgApp` crashed at game start. The
  loader refuses to patch unless only SceShellUI has the target's module. It draws with `ImageBox` widgets only
  (its own pictures and glyphs, written to `/user/data/ps5-stream/hud_*.png`), reads the controller in
  SceShellUI and talks to the daemon at `127.0.0.1:8083` (`GET /api/hud/state`, `POST
  /api/stream/start`, `/api/stream/stop`, `/api/pause`, `/api/config`, `/api/quit`).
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
| In-game menu (0.2.0, ticks from `MainTask.OnUpdate`) | PS5 12.40: ticks every frame, opens from the panel, GTA V starts without errors |
| Game name in the title, firmware in the panel | works on a PS5 12.40 |
| Firmware other than 12.40 | **not checked** |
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

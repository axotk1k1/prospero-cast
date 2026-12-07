# ProsperoCast

**Stream PS5 gameplay to YouTube Live without signing in to PSN.** A background homebrew payload for a
jailbroken PS5 with a web panel on port `8083`.

[Русский](#по-русски)

## Features

- **1080p60 game video and sound, no re-encoding:** the VP9 and Opus that the PS5 makes for a manual
  WebM clip are read from `SceAvCapture`'s memory and uploaded over YouTube's DASH ingestion.
  Service memory is only read.
- **Account linking in the panel:** load the OAuth client JSON from Google Cloud, scan a QR code.
  Browser sign-in (PKCE) as a fallback.
- **Automatic broadcasts:** title, description, privacy and "made for kids" are set in the panel; the
  broadcast is created when pictures arrive and completed by *Stop Stream*.
- **Controller menu** on the console (shown as notifications) and a **quick page** `/overlay`: go live,
  pause, visibility, link, telemetry, quit.
- **Web panel** for phone and desktop, English and Russian, stream health and log. Fully
  self-contained: no external scripts, fonts or images.
- **Own DASH ingestion URL** instead of a linked account, and an RTMP/RTMPS mode that sends a **test
  signal only** (colour bars and silence).

## Requirements

- A PS5 on firmware **12.40** with an ELF loader (port 9021), for example from
  [ps5-payload-dev](https://github.com/ps5-payload-dev). Capture depends on offsets of this firmware;
  other versions are not supported.
- PS5 capture settings: video clip format **WebM**, resolution **1080p**.
- A YouTube channel with [live streaming enabled](https://support.google.com/youtube/answer/2474026).
- A Google Cloud project of your own (free), see below.
- Upload bandwidth of 25 Mbit/s or more (the video is about 18 Mbit/s).

## Google Cloud setup (once)

1. [Enable **YouTube Data API v3**](https://console.cloud.google.com/apis/library/youtube.googleapis.com)
   in a new or existing project.
2. Set up the OAuth consent screen (External).
3. [Credentials](https://console.cloud.google.com/apis/credentials) → *Create credentials* → *OAuth
   client ID* → type **TVs and Limited Input devices** → download the JSON.

While the app is in *Testing* status, add yourself as a test user; Google then revokes the link after
**7 days**. Publishing the app (*In production*) removes that limit; an unverified app shows a warning
at sign-in.

## Install and run

Build (see below), then either send the payload from a PC:

```bash
make deploy PS5_HOST=<PS5 IP>     # prospero-deploy -h <PS5 IP> -p 9021 prospero-cast.elf
```

or copy `prospero-cast.elf` to your payload loader (for example Payload Guest) and start it there. A
notification shows the panel port. Starting a new copy asks the old one to quit.

## Going live

1. Open `http://<PS5 IP>:8083` on a phone or computer.
2. **Settings** → *Load JSON from Google Cloud* → *Link the account by QR code* → enter the code at
   `google.com/device`. Needed once.
3. **Dashboard:** fill in the stream info, press **Go Live**.
4. On the PS5: **Create** button → **Start new recording** (before or after *Go Live*).
5. The broadcast is created when pictures arrive. **Stop Stream** completes it. **Quit Payload** ends
   the program.

A PS5 recording lasts at most **60 minutes**. Stopping it does not end the broadcast: the panel waits,
and a new recording is meant to continue it.

**Stream key.** The upload goes only to a YouTube stream of ingestion type **DASH**. The saved one is
used while it fits the captured picture; otherwise another DASH stream of the account is taken, or one
is made. *Settings* → *YouTube DASH* shows the key's type (*Check the key*) and can make a new one; old
streams stay on the account.

Without a linked account, paste your own DASH ingestion URL in Settings; the stream info is then unused.

**Fallback sign-in (PKCE)** needs a *Desktop app* or *Web application* client. It returns to
`http://127.0.0.1:8083/api/oauth/callback` (add it to the redirect URIs of a web client); from another
device, paste the address from the browser into the panel. A `youtube_auth.json` saved by ProsperoCast
on another machine can be loaded with the same JSON button and brings the link with it.

## Controller menu and quick page

Hold **L1 + R1 + Touchpad** (click the touch pad; *Settings* offers L1 + R1 + d-pad instead) for two
seconds: ◀ ▶ choose among six actions, × activates, ○ or the shortcut again closes. While the menu is
open the game gets a resting controller. The web browser is never opened.

**The controller shortcut is off until you switch it on** (*Settings* → *Hook the controller in the
running game*). A payload cannot read the controller on firmware 12.40 (`scePadOpen` answers
`0x809b0081`), so ProsperoCast routes the running game's `scePadReadState` through a few instructions
placed in the game's memory. **This changes the game's process:** the shortcut has worked on a PS5 12.40,
but the game may crash or the console hang. Do not use it in online games, with other patchers of the same
game, or when losing unsaved progress would hurt. It is installed 30 s after a game starts and removed
when you switch it off or quit the payload. `stream.log` reports each step (`pad hook: …`).

### How the menu is shown

- **As PS5 notifications**, unless it can be drawn. A notification appears half a second after the
  selection rests; the console may queue them, so move slowly. They may show up in the broadcast.
- **Drawn into the game's frame** only if you also switch on *Draw the menu into the game's frame*
  **before starting the game**, the game's flips pass `sceVideoOutSubmitFlip` (searched for in the
  game and its graphics libraries), and it registers **linear** 32-bit buffers. **Expect most PS5 games not to qualify**: they use tiled buffers or flip
  another way. Then nothing is written to the picture and `stream.log` says why (`screen menu: …`); if
  the buffers are known, opening the menu saves a **copy of one frame buffer** (read only) to
  `/data/ps5-stream/frame.bin` and `frame.txt`, for finding out their layout.
  Never run on a console; it changes two import entries of a starting game and holds its flip for up to
  8 ms while the menu is shown. It may crash the game or the console.
- The menu closes by itself after 20 s without a button. Go live, stop, pause and quit need × twice.
  *Pause* holds back the upload and cuts the pause out of the timeline; the broadcast stays open. How
  YouTube takes a long pause is not tested. Visibility can only be changed between broadcasts. A QR
  code is on `/overlay` only.
- `/overlay` is a full-screen control page for a phone or PC (the *Overlay* button of the panel).

The hooking technique is that of [LPZ Framegen](https://github.com/Lilpez/LPZ-Framegen) by Lilpez
(GPL-3.0-or-later).

## Status

| What | State |
|---|---|
| Capture, automatic broadcast, DASH to YouTube from a PS5 12.40 | **works** (live test, about 75 s on air) |
| Account linking on the console | **works** |
| Long sessions, the 60 minute limit, pause and a new recording | tested in simulation only |
| JSON import, settings surviving a console reboot | tested on Linux only |
| Effect on game performance | not measured |
| `/overlay` page | tested on Linux |
| Controller menu in notifications | tested on Linux; **never run on a PS5** |
| Menu drawn into the frame | tested on Linux against a pretend game; **never run on a PS5** |
| Controller hook in a game | shortcut worked on a PS5 12.40; closing a game with it not reported |
| RTMP / RTMPS test signal | tested on Linux against a local ffmpeg server |

## Privacy and safety

- What is broadcast is what the PS5 puts into a video clip. Microphone, party chat and notifications
  depend on your capture settings: check with a **Private** broadcast first.
- Data is kept in `/data/ps5-stream/`: `config.json` (stream key and ingestion URL in clear text),
  `youtube_auth.json` (client secret and tokens), `stream.log`.
- The panel has **no password and uses plain HTTP**. Anyone on your network can control the stream and
  the linked account, and secrets cross the network unencrypted when you save them. Use a trusted
  network and never forward port 8083.
- Unofficial software, not affiliated with Sony or Google. Use at your own risk.

## Build

```bash
make          # prospero-cast.elf and the research tools (PS5_PAYLOAD_SDK, default /opt/ps5-payload-sdk, with OpenSSL)
make check    # strings audit of the ELFs: no private IPs or stream keys
make test     # end-to-end tests on Linux (python3, ffmpeg, openssl; node and zbar for the QR test)
make host     # the same daemon for Linux: build/prospero-cast-host --data build/data --port 8083
```

The PS5 build embeds the SDK's CA bundle. The Linux build uses the system trust store
(`PS5STREAM_CA_FILE` overrides it) and replays records saved from a console instead of capturing:
`PS5STREAM_VP9_REC=… PS5STREAM_OPUS_REC=…`.

`tools/` and the targets `shm-watch`, `shm-dump` and `dump` are research tools; findings are in
[docs/AUDIT.md](docs/AUDIT.md). Their output holds game picture and sound or system modules: keep it
private and never commit it.

## License

ProsperoCast is free software under the [GNU General Public License](LICENSE), version 3 or (at your
option) any later version. It comes with no warranty. The controller hook follows
[LPZ Framegen](https://github.com/Lilpez/LPZ-Framegen), the tiled buffer layout
[ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg), both GPL-3.0. The in-game HUD's lettering is rendered
from [Inter](https://github.com/rsms/inter), under the [SIL Open Font License](tools/shell_overlay/Inter-LICENSE.txt).

## По-русски

**Трансляция игры с PS5 на YouTube Live без входа в PSN** — фоновая нагрузка для взломанной PS5 с
веб-панелью на порту `8083`. VP9 1080p60 и Opus, которые консоль готовит для ручной записи клипа,
читаются из памяти `SceAvCapture` и отправляются на YouTube по DASH без перекодирования.

**Меню с геймпада:** **L1 + R1 + Touchpad** (2 с; другие сочетания — в Settings): ◀ ▶ выбор, × действие,
○ закрыть. Показывается уведомлениями PS5; поверх кадра рисуется только в играх с линейными буферами
(таких, вероятно, мало). Обе функции выключены по умолчанию и меняют память игры. Страница `/overlay` —
для телефона и ПК.

**Нужно:** PS5 с прошивкой **12.40** и ELF-загрузчиком; формат видеоклипов **WebM**, 1080p; канал
YouTube с включёнными трансляциями; свой проект Google Cloud; отдача от 25 Мбит/с.

1. В [Google Cloud](https://console.cloud.google.com/apis/library/youtube.googleapis.com) включите
   **YouTube Data API v3**, создайте [OAuth-клиент](https://console.cloud.google.com/apis/credentials)
   типа **TVs and Limited Input devices** и скачайте JSON. В статусе *Testing* привязка живёт 7 дней.
2. `make deploy PS5_HOST=<IP_PS5>` или запустите `prospero-cast.elf` из своего загрузчика
   (например, Payload Guest).
3. `http://<IP_PS5>:8083` → **Settings** → *Загрузить JSON из Google Cloud* → *Привязать аккаунт по
   QR-коду*.
4. **Go Live** в панели, на PS5 кнопка Create → **Начать новую запись**. **Stop Stream** завершает эфир.

Запись на PS5 длится не больше 60 минут; пауза и новая запись пока проверены только на имитации.
В эфир попадает то, что попадает в запись клипа: сначала проверьте на приватной трансляции. Панель
без пароля и по HTTP — только доверенная сеть. Данные лежат в `/data/ps5-stream/`.

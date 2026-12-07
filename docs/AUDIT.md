# API audit and chosen stack / Аудит API и выбранный стек

Date: 2026-11-29. Target: PS5 firmware 12.40.
Sources: `/opt/ps5-payload-sdk` (headers, link stubs, OpenSSL/curl port) and other code on this
machine. **No system `.sprx` on the console was examined** and nothing below has been confirmed on
hardware: the console was unreachable during the audit; when it answered later the same day, no FTP
or SSH service was open (of the ports tried only 8082 accepted connections).

## 1. Video capture — not available

| Candidate | In the SDK | Finding |
|---|---|---|
| `libSceVideoOut` | stub with `sceVideoOutGetBufferInformation`, `…RegisterBuffers*` | The calls take a video-out handle of the calling process. No prototype for reading another process's buffers. |
| Reading game memory (`mdbg_copyout`, `kernel_proc_copyout`) | yes | Reads process memory. Finding the live framebuffer, reading GPU memory and undoing its tiling are all unsolved here, and the CPU cost at 1080p60 conflicts with "no stutter". |
| `libSceScreenShot`, `libSceVideoRecording`, Share service | no stub, no header | ABI unknown. |
| `libSceRemoteplay` | stub | Only management calls (PIN, registration, status). None returns frames. |
| Remote Play client over loopback | no client code locally | Would need the whole Remote Play protocol and console registration; not attempted. |

## 2. Game audio capture — not available

`libSceAudioOut` exports `sceAudioOutSetRecMode` and playback calls; no loopback read call with a
known meaning. `libSceAudioIn` (a hand-written stub) opens microphones. No share-service
audio API is described.

## 3. Encoding and transport

| Need | Finding |
|---|---|
| Hardware H.264 (`libSceVencCore` or similar) | no stub, no header |
| `libSceVideodec` | no stub; a decoder in any case |
| AAC via `SceAjm` | no stub, no header |
| FFmpeg / x264 / librtmp for PS5 | not installed in the SDK (host copies are Linux builds) |
| TLS | OpenSSL 3.5.2 static + CA bundle: **available** |
| Sockets, DNS, pthreads | available |

## Chosen stack

| Layer | Choice |
|---|---|
| Video | `source.h` interface; only implementation: generated test signal (own minimal H.264 baseline writer) |
| Audio | silent AAC-LC 48 kHz stereo frames |
| RTMP/RTMPS | own publishing client on BSD sockets + SDK OpenSSL |
| Panel | built-in HTTP server, embedded page |
| Notifications | `sceKernelSendNotificationRequest` |
| Priority | `scePthreadSetprio(…, 767)` on the stream thread |

x264 was rejected even as a later option for game video: software encoding competes with the game
for CPU.

## Console results, 2026-11-29, firmware 0x12400009

Read through `web-file-mgr` (port 8888) and `klogsrv` (port 3232). The sections above describe the
SDK only; this one adds what the console showed.

### Observed

- [`console/probe-12.40.log`](console/probe-12.40.log): the 0.1.0 probe. Present among others:
  `libSceAvcap2`, `libSceAvcap2mvr`, `libSceVenc`, `libSceVideoRecording(.native)`,
  `libSceVideoCoreInterface`, `libSceVideoCoreServerInterface`, `libSceGameLiveStreaming`,
  `libSceRemoteplay`, `libSceScreenShot`, `libSceShare*`, `libSceShareInternal.native`,
  `libSceAudioSystem`, `libSceAudioIn`. `libSceGnmDriver` and `libSceAgcDriver` are in the folder
  listing too. No `libSceShareService` file was seen in the four library folders.
- Resolved: `sceVideoOutOpen`, `sceVideoOutGetBufferInformation`, `sceVideoOutGetBufferLabelAddress`,
  `sceScreenShotCapture`, `sceScreenShotSetParam`, `sceScreenShotEnable`. Resolving a name says
  nothing about whether a payload may call it or what it does.
- The log ends at `loading libSceVideoRecording.sprx`. The libraries after it were never examined.
- The kernel log lists running services `SceAvCapture`, `SceRemotePlay`, `SceGameLiveStreaming`
  and `SceMediaCoreServer`.
- The module files are encrypted SELF containers (checked on `libSceVenc.sprx`: segments flagged
  encrypted, entropy 8.0). They cannot be disassembled from the file system copy.
- TCP port 9295 (used by Remote Play) accepts connections.

### The 0.1.0 hang

The probe ran `dlopen` inside the daemon. `libSceVideoRecording.sprx` never returned. The process
stayed listed in memory statistics, but every new connection to 8083 was reset, including idle
ones, which fits a full accept queue. Why the accept loop stopped along with the probing thread
(a held loader lock, or a crash that left the process suspended) was not established.
0.1.1 loads no system module. `stream.log` held only the two start-up lines.

### Capture paths

| Path | Verdict |
|---|---|
| Load capture libraries into the payload | `libSceVideoRecording` hangs. Others untried; not in the daemon. |
| `libSceVideoOut` | Resolves, but works on the caller's own video handle. |
| `libSceScreenShot` | Resolves. Nothing suggests it can feed 30–60 fps; behaviour from a payload unknown. |
| GPU drivers (`Gnm`, `Agc`) | Command submission, not a capture service. |
| **System pipeline: `SceAvCapture` + `libSceAvcap2` + `libSceVenc`** | **Research first.** Hypothesis from names only: the capture service feeds encoded picture and sound to Remote Play and live streaming. |
| Remote Play client on port 9295 | Second choice: large protocol, registration, Opus to AAC; no client code locally. |

No working capture path for this payload is established.

### Next step: `ps5-capture-dump.elf`

A one-shot payload (`tools/capture_dump.c`). It loads and calls nothing: for the four services it
writes their memory maps, which candidate modules they have loaded, which candidate symbols
resolve, and copies those images from memory into `/data/ps5-stream/dump/`. **Never run on a
console yet.** It reads system process memory with kernel help, so a freeze or kernel panic is
possible: close games first. `report.txt` is flushed before every read. The dumps are Sony code:
keep them out of git and do not share them.

With the dumps, answer in order:
1. Which service imports `libSceAvcap2` / `libSceVenc`, and through which calls?
2. How do frames reach a client (direct call, IPMI message, shared memory), and what privilege
   does the service check?
3. Can a payload become such a client without disturbing the game or the service?
4. Which audio format comes with it?

Only then write `source_capture.c` behind `source.h`. If question 3 fails, this path is closed.

### `ps5-capture-dump.elf` run, 2026-11-29 (after reboot)

Ran cleanly: no freeze, no kernel panic observed. Examined `SceAvCapture` (pid 61),
`SceRemotePlay` (pid 62), `SceGameLiveStreaming` (pid 64), `SceMediaCoreServer` (pid 66).
13 files, ~10.5 MiB, copied to `dump_work/` and deleted from the console afterward.
Dumps are kept out of git (`.gitignore`) and are Sony code: do not share them.

**Which service loads what** (this settles who does the work):

| Service | Loads | Resolves |
|---|---|---|
| `SceAvCapture` | `libSceVenc` (hardware encoder), `libSceAudioIn` | `sceVencCreateEncoder`, `sceVencQueryMemorySize`, `sceAudioInOpen`, `sceAudioInInput` |
| `SceGameLiveStreaming`, `SceRemotePlay` | `libSceAvcap2` (client), `libSceShareInternal.native`, `libSceAudioIn` | `sceAvcap2Initialize`, `sceAvcap2Start` |
| `SceMediaCoreServer` | none of the candidates | — |

So `SceAvCapture` alone touches the hardware encoder and holds the raw capture; the other two
are **consumers** that reach it through `libSceAvcap2`, a thin client library, not a second
encoder. This is the real shape of the pipeline the names only hinted at.

**`libSceAvcap2` disassembled** (segments decrypted in memory; mapped with
`dump_work/map.py`, read with `objdump -b binary -m i386:x86-64`):

- Strings: `SceAvcap2Ipc`, `SceAvcap2IpcClient`, `SceAvcap2LibRes_Rwlk`, and three shared-memory
  name stems — `shm_image`, `shm_scap`, `shm_ucap` — plus a per-consumer event flag
  `/evf_ucap_%06x` (the `%06x` is filled with a PID or session id, the same pattern libSceAudioIn
  uses for its own `/evfAin%08x`/`/shmAin%08x`).
- `sceAvcap2Initialize` and `sceAvcap2Start` are thin, lock-guarded wrappers (the
  `SceAvcap2LibRes_Rwlk` read/write lock) around an internal object. `Start` refuses to run
  unless `Initialize` has already set the object's state byte to 1, and otherwise returns a
  sentinel (`0x81950001`) that looks like an "IPC not connected" error code, not a capability code.
  The real work happens through a C++ virtual call at `vtable+0x80` on an IPC client object — the
  classic IPMI pattern also seen in `libSceAudioIn` (`AuinIpmiClientConnectPort`,
  `AuinIpmiClientConnectDevice`) and in `libSceShareInternal.native` (`SceShareLibIpmiService`).
  No higher-level "open"/"capture" symbol resolves by name: those verbs are almost certainly sent
  as serialized IPMI messages inside `Start`, not separate exported functions, so guessing more
  function names will not reveal them.
- In `SceGameLiveStreaming`'s own program image, `Initialize`'s resolved address sits in exactly
  one GOT slot; `Start`'s does not appear anywhere as a raw pointer, meaning that process had
  never actually resolved/called `Start` in this snapshot (lazy binding, not yet touched). This
  snapshot caught the service idle, with no broadcast running — expected, since no game or share
  feature was active when the dump ran.
- `libSceVenc`'s two resolved symbols sit inside `SceAvCapture` only; no other examined process
  references them. Raw hardware encoding is not reachable even through `libSceAvcap2`: the client
  library only consumes what `SceAvCapture` already produced.

**Operational finding, logged independently of this analysis:** sending `ps5-youtube-stream.elf`
0.1.1 after 0.1.0 had hung in `dlopen("libSceVideoRecording.sprx")` did *not* recover the port.
0.1.1's `kill_stale()` found the old process by name and `kill(SIGKILL)` returned success (the
kernel log read `ending unresponsive copy, pid 97: signal sent`), but the port stayed busy for the
remaining ~20 s of retries and 0.1.1 exited. The old process was still consuming memory in the
shell's FMEM listing throughout. This matches a thread stuck inside a kernel-side wait that even
`SIGKILL` cannot interrupt until it returns — consistent with the loader deadlock itself, not with
`kill_stale()` being wrong. The console needed a full reboot (done by the user) to recover; no
other mitigation in 0.1.1 fixes this specific case. **Avoid calling `dlopen` on
`libSceVideoRecording.sprx` (or anything else outside the directory-listing probe) from this
payload until that specific module is understood**, and if a copy ever hangs like this again,
reboot rather than waiting on `kill_stale()`.

### Recommended next step, revised

Calling into `sceAvcap2Initialize`/`Start` blind from a homebrew payload is **not recommended
yet**: the real verbs travel as serialized IPMI messages whose layout is still unknown, this is a
system service shared with real app/DRM state, and a malformed message is a kernel-level IPC path,
not a userspace one — the failure mode is unknown and could be worse than a hung process. A safer
way to learn the protocol: trigger the PS5's own Share/Record/Remote Play feature by hand (not from
this payload) and, while it runs, use `ps5-capture-dump.elf` (or a variant that also dumps the
`shm_image`/`shm_scap`/`shm_ucap` shared-memory contents by name, not just module code) to look at
*already-flowing* capture data and a populated request struct, instead of constructing one from
scratch. That observes the protocol instead of guessing it.


---

## Кратко по-русски

По консоли (12.40): модули `libSceAvcap2`, `libSceVenc`, `libSceVideoRecording` и другие есть,
системные службы захвата запущены, но файлы модулей зашифрованы. Загрузка `libSceVideoRecording` в
процесс нагрузки вешает его. Рабочий путь захвата пока не установлен; следующий шаг — снять образы
модулей из памяти служб программой `ps5-capture-dump.elf` и разобрать их. В эфир по-прежнему идёт
тестовый сигнал и тишина.

## 2026-12-03: shared memory layout from static analysis, `ps5-shm-dump.elf`

0.1.1 was sent to the console on this date; `/api/status` answered with version 0.1.1.

From the disassembly of `SceAvCapture` and `libSceAvcap2` (static, not yet confirmed at run time):

- `shm_image_%06x`, `shm_scap_%06x`, `shm_ucap_%06x` are not openable names. The service creates the
  memory with `shm_open(SHM_ANON)`; the string is passed along with the mapping, apparently as its
  label. The client receives the descriptor through a local (`AF_UNIX`) socket and maps it with the
  size from `fstat`. Client protection values: scap `1`, image `3`, ucap `0x33`.
- `shm_scap` starts with a 16-byte header written as `{u32 size, u32 0x10, u32 0x10, u32 0}`; data
  follows. The meaning of the two `0x10` fields (probably read/write offsets) is a hypothesis.
- Wrapper objects in the service's heap: vtable, `+8` address, `+0x10` size, `+0x18` descriptor.
  Vtable offsets in the program image: scap `0x298e0` (id at `+0xd0`), image `0x29900` (`+0x88`),
  ucap `0x29940` (`+0x90`).
- Other names in the service: `/physhm_venc_cpugpu_r|i`, `/physhm_venc_gpu_r|i`, `shm_acap.*`
  (system audio), `/evf_ucap_%06x`, `/evf_ecap_%06x`. Which buffer carries H.264 is unknown.

`make shm-dump` builds `tools/shm_dump.c`. It only reads process memory (`mdbg_copyout`) and sysctl
tables, and writes to `/data/ps5-stream/shm_dump/` and `shm_report.txt`. **Not yet run.** Run it
during a manual video clip recording.

## 2026-12-03: `ps5upload` review (v13.0.22, commit 19f76b1d)

Read only, nothing built or run. `ps5upload` does not use `libSceAvcap2`, `libSceVenc` or the shared
memory. It is a Remote Play client (running on a computer or phone) against the console's own
service: TCP 9295, UDP 9296; H.264/HEVC Annex-B video and 48 kHz Opus sound. Its "Go live" re-frames
the video into FLV without re-encoding and converts Opus to AAC-LC. Pairing uses
`sceRemoteplayGeneratePinCode` / `ConfirmDeviceRegist` in a payload; it needs a user with an account
ID (offline activation) and Remote Play enabled. A controller picking the streaming user on the
console ends the session, so playing while streaming needs a second user. The stream code is a
port of chiaki-ng (AGPL-3.0). Not established: a client on the console itself over 127.0.0.1; this
route on firmware 12.40. `ps5-shm-dump.elf` is on hold, not needed for this route.

## 2026-12-03: `ps5-shm-dump.elf` run, direct capture confirmed readable

Firmware 12.40, console menu on screen, manual video clip recording running. The dumper finished
(227 files, about 50 MiB copied), no freeze or panic seen; the panel still answered afterwards.
Four named buffers: `scap` ids `3b3ba2` (2 MiB), `b339b9` (384 KiB), `1138df` (128 KiB) and
`image_3b3ba2` (240 KiB, all `0x80`). No `ucap` object. Descriptor tables were not readable.

Ring (`shm_scap`): `{u32 size, u32 write, u32 reserve_end, u32 wraps}`, data from `+0x10`, records
wrap at the end. `reserve_end - write` = 16 + meta + data_max. Record:
`{u32 meta_size, u32 data_max, u32 data_size, u32 0}`, meta, data, padded to 4 bytes.

| Ring | meta / data_max | Content |
|---|---|---|
| `3b3ba2` | `0x480` / `0x54600` | HEVC Main L4.0 1280x720, 59.94 fps, Annex-B, one access unit per record, not encrypted |
| `b339b9` | `0x10` / `0xc000` | one record per 1024 samples at 48 kHz (pts step 5120 at 240 kHz); all zeros in this dump |
| `1138df` | `0x18` / `0x800` | pts all ones, data all zeros; purpose unknown |

Video meta: `+0x18` u64 pts (240 kHz, step 4004), `+0x20` previous pts, `+0x30` u32 frame counter,
`+0x38` u64 seconds, `+0x40` u64 nanoseconds, `+0x4c` width, `+0x50` height, `+0x58` u64 counter
(looks like TSC), `+0x60` unknown. Audio meta (`b339b9`): `+0x08` u64 pts, same time base.

A 3.9 MiB private buffer of the service held VPS/SPS/PPS, one IDR and 2051 P pictures; ffmpeg
decoded 2052 pictures from it (one complaint about trailing bytes) showing the console menu. All
1188 access units of one ring snapshot were found in it. **No further key frame in those ~34 s.**

Analysis: `python3 -I tools/shm_analyze.py dump_work/shm dump_work/shm_out`.

Open: key frame interval over longer time and scene changes; whether the ring runs without the
manual recording; sound format (needs a dump with audible sound); torn reads while following the
ring live; HEVC over RTMP (enhanced FLV) in `rtmp.c`; AAC encoding on the console.

## 2026-12-03: `ps5-shm-watch.elf` (not yet run) and HEVC over Enhanced RTMP

The old dump files were deleted from the console.

`make shm-watch` builds `tools/shm_watch.c` with the ring follower `tools/shm_ring.h`: 90 s, read
only, asks by notification to start a new recording, and at 60 s to stop it. Saves records to
`/data/ps5-stream/watch/` (video 110 MB, sound 34 MB, other 4 MB; key frames beyond that) and logs
key frames, resolution and pts changes, sound levels and per-second figures to `watch_report.txt`.
Tested on the host only, against a simulated service (`tests/test_watch.py`).

`rtmp.c`/`stream.c` can publish HEVC: `fourCcList` `hvc1` in `connect`, sequence start with `hvcC`
(`src/hevc.c`), then `PacketTypeCodedFramesX`. The payload still sends the H.264 test signal.
`make host-hevc` replays an Annex-B file (`PS5STREAM_HEVC_FILE`). A local ffmpeg server received
1193 pictures of the console capture (its last, padded access unit cut off) and decoded them without
errors. **YouTube ingest of this stream is untested.** For the capture source, `source.h` still
needs to carry the capture's own timestamps instead of the preset's frame rate.

## 2026-12-03: `ps5-shm-watch.elf` run (90 s, game running, records in `dump_work/watch/`)

| ring | contents | when present |
|---|---|---|
| scap 2 MiB | HEVC 720p59.94, includes system UI (control centre overlay) | already at start, before the new recording |
| scap 384 KiB | PCM float32, 12 channels, 48 kHz, 1024 samples a record; only channels 0/1 non-zero | already at start |
| scap 3 MiB, meta 0x480 / data_max 0xbdd80 | **VP9 profile 0, 1920x1080 (coded 1088) 59.94 fps, key frame every 30 frames**, ~18 Mbit/s in play, no UI overlay in the sampled frames | appeared at 12.7 s with the new recording |
| scap 128 KiB, data_max 0x5e0 | **Opus 48 kHz stereo, 20 ms packets, ~96 kbit/s** | same |

- VP9 runs of 570 and 1800 consecutive frames decode without errors; VP9 + Opus remux into WebM
  without transcoding. Opus matches PCM channels 0/1 at equal pts (correlation 0.97-0.998, level 1.0).
- HEVC IDRs are irregular: 9 in 90 s (first at 11.7 s, none after 50.8 s).
- The watcher's key frame lines for the VP9 ring ("H.264?") are false: its parser does not know VP9.
  After the video byte cap (about 52 s) only what it took for key frames was saved.
- Follower: 0 lost; 2 resyncs on each recording ring, and one record with a garbage meta block was
  delivered at 22.2 s (2 VP9 frames missing there). Cause not determined; fix before live use.
- The VP9 ring kept filling after the 60 s "stop" notice. Whether the recording was actually stopped
  then is not yet confirmed by the user.
- YouTube docs (read through a fetch agent): RTMP/RTMPS list H.264 only, HLS H.264/HEVC, DASH
  H.264/VP9; DASH accepts WebM VP9 + Opus, 1-5 s segments, GOP about 2 s (< 8 s), HTTP PUT, endpoint
  created through the Live Streaming API.
  https://developers.google.com/youtube/v3/live/guides/ingestion-protocol-comparison
  https://developers.google.com/youtube/data/live/guides/encoding-with-dash

## 2026-12-03: ring writer rules, and DASH output (host only so far)

User confirmed: the recording was started about 12 s into the watch and was **not** stopped, so
nothing is known about the VP9 rings outliving a recording. Console copies of the watch files were
deleted.

**Corrupt record at 22.2 s, cause found** (saved bytes, then the writer in `SceAvCapture`): the
16-byte prefix and the meta block are never split. What does not fit before the end of the ring
moves to its start; only data wraps. A prefix goes to the start when under 16 bytes remain; `write`
may equal `size`. The follower read the meta across the end (garbage record, a second resync) and
had rejected the record before it because the next reservation includes the skipped bytes (keyframe
571 lost). The writer publishes `write` after `data_size` and the data; it advances `wraps` just
before `write`, a second race that showed as false overruns in the simulation. `shm_ring.h` fixed;
`tests/watch_sim.c` now writes by these rules, and the previous reader fails it (3 bad, 7 false
losses and restarts). Not yet run on the console.

**DASH:** `src/webm.c` (init segment, clusters), `src/dash.c` (cuts at the first video key frame
after 1.9 s, manifest with a data: URL init segment, HTTP PUT over TLS, retries as YouTube
describes, 401 ends the session), `src/net.c` (transport shared with RTMP), panel fields. The
ingestion URL is write-only and not logged. `src/media.h` is the source interface; the payload has
only `media_none.c`, **console capture for DASH is not implemented**. Host replay
(`PS5STREAM_VP9_REC`, `PS5STREAM_OPUS_REC`) of the real records to a local HTTPS server: 16
segments (up to 6.5 MB), 1919 VP9 frames and 1602 Opus packets decode without errors, no gap over
17 ms. The only stretch with complete audio is the first ~8 s of the recording (loading screens),
repeated. Frames are coded 1920x1088; the 8 extra rows are not cropped.
**Not tested against YouTube.** `tools/youtube_dash.py` (tried against a mock only) creates the
stream and broadcast.

## 2026-12-03: YouTube account linking in the panel (host only)

`src/youtube.c`: OAuth device flow (the `youtube` scope is on Google's device-flow list), browser
redirect with PKCE to `127.0.0.1:<panel>/api/oauth/callback` (or the address pasted into the panel),
refresh before every broadcast, `liveStreams.insert` (one reusable DASH stream, kept by id),
`liveBroadcasts.insert` + `bind` (auto start and stop, no monitor stream), `transition` to
`complete` on stop or failure. A saved DASH URL takes precedence. The source is opened first, so
the payload, which has no DASH capture, creates no broadcasts. Secrets: `youtube_auth.json`, 0600.
`src/https.c` does the API requests; `trust.c` holds the certificate bundle.

Tested only against a stand-in Google (`tests/test_youtube.py`); the panel's QR codes scan with
zbar. Not tested: real Google endpoints, TLS and DNS to Google from the console. Google's docs
(through a fetch agent): refresh tokens of an External app in *Testing* expire after 7 days.
https://developers.google.com/identity/protocols/oauth2/limited-input-device

## 2026-12-03: ProsperoCast 1.0.0, console capture source

The user confirmed that DASH from the Linux build (console records) reached a real YouTube broadcast
through the linked account, 59.9 fps. The panel showed 0 kbit/s at the start: bytes were counted per
one-second window while segments are accepted every two seconds. The rate is now taken from the last
three accepted segments and their media duration.

`src/source_capture.c` replaces the placeholder. Read only (`mdbg_copyout`): ring wrapper objects are
found by vtable (base+0x298e0) in the service's writable memory; rings are classified by their first
new record (meta 0x480 with a VP9 frame marker; meta 0x10 with data_max <= 0x1000 for Opus), all
others ignored. Existing contents are skipped at opening, so a finished recording is not sent. Video
starts on a key frame, again after any frame counter gap; both tracks share the 240 kHz pts clock and
are merged on one timeline from which pauses are removed. The broadcast is created only after pictures
arrive, with auto-stop off so that a pause (or the 60 minute recording limit) does not end it.

Before the live test below it was verified in `tests/test_capture.py` against a simulated service only. Open questions for the console:
whether the VP9/Opus rings appear for every recording as in the one examined run, what happens to
them when a recording stops, whether the search keeps up, the load on the game, DNS/TLS to Google,
and whether YouTube accepts a resumed stream after a long pause.

### Live test on the console, 2026-12-03

Reported by the user with their log, firmware 12.40: ProsperoCast read `SceAvCapture`, linked the
account on the console, created a broadcast, uploaded VP9 1080p60 and Opus to YouTube and completed
the broadcast on stop; they report that it works very well. About 23 s passed between *Go Live* and
the VP9 ring (the log does not show when the recording was started), 5 s more to the Opus ring, and
the stream was running for 75 s. This closes the questions about the rings appearing, DNS and TLS to
Google. Still open: long sessions, what a stopped recording does to the rings, resuming after a
pause, and the load on the game.

## 2026-12-03: controller shortcut and overlay (not yet run on the console)

`src/pad_hotkey.c` polls `libScePad` (foreground user, `scePadOpen`, falling back to
`scePadGetHandle`; `scePadSetProcessPrivilege(1)` asks for input without the focus) and opens
`/overlay` with `sceSystemServiceLaunchWebBrowser`, as the SDK's browser sample does. The prototypes
and the position of the button word at the start of `ScePadData` are assumptions taken from common
homebrew use; the SDK has link stubs only. Open on the console: whether the three libraries load in a
payload, whether any buttons arrive while a game is in front, whether the browser opens, whether it
passes `×`/d-pad to the page as well, and what the recording captures while it is shown. No way of
closing the browser is used: ending an application by id could end the game.

## 2026-12-03: first console run of the shortcut, and the LPZ Framegen review

Console (12.40) log: the ELF loaded with the three added libraries; `scePadSetProcessPrivilege` 0x0;
`scePadOpen` 0x809b0081, so no buttons. Other projects' public reports agree that a plain payload
cannot open the controller.

LPZ Framegen (commit 6aea0be, read only, nothing built or run, clone deleted):

- Buttons: no reading from the payload. The `scePadReadState` entry in the import table of one title
  (PPSA38500, fixed address) is replaced by a routine placed at the end of the game's `.eh_frame`; it
  records the buttons, and while the menu is open or a shortcut is down returns the intercepted bit
  with centred sticks. The injector polls those words with `kernel_proc_copyout`.
- Menu: not a system overlay. The panel is rendered by the injector into an image, uploaded into the
  game's GPU memory, and blended onto the frame by a compute shader added to the game's command list
  at a patched flip call (fixed address, the title's own display buffers and formats), as part of its
  frame generation pipeline.

`src/pad_hook.c` takes over the first, searching for the import entry instead of knowing it, with its
own routine; opt-in. The second was not taken over: it depends on per-title addresses and a GPU
pipeline for that title. The earlier idea of finding controller samples in `SceShellUI`'s memory was
written but dropped before any console run. Open on the console: whether the module record at
proc+0x3e8 and its `.eh_frame` fields hold on 12.40, whether the game imports `scePadReadState`,
whether the system tolerates the changed pages, and whether the browser opens.

## 2026-12-03: the menu without a browser

On the console (12.40) the shortcut worked through the pad hook; the browser it opened was unwanted,
and the launch was removed.

LPZ Framegen read again (commit 6aea0be, read only, clone deleted). Its "60 FPS / GAME 30" counter is
not universal: the injector only accepts PPSA38500. Counter and menu are compute dispatches in the
command list of frame generation, added at a call patched at a fixed address, with prebuilt shaders and
image descriptors for that title's tiled 4K display buffers.

`src/video_overlay.c` does the part that needs no per-title work: it routes the game's
`sceVideoOutRegisterBuffers2` and `sceVideoOutSubmitFlip` imports through the code cave and blends the
menu into the buffer about to be flipped, for linear uncompressed B8G8R8A8/R8G8B8A8 buffers only.
Structure layout and pixel format values: the Kyty emulator
(github.com/InoriRus/Kyty, VideoOut.cpp), which accepts tiling mode 0 (tiled) only; that 1 means
linear follows the PS4 convention and is not confirmed. Everything else falls back to notifications
(`src/menu.c`).

Unknown until run on a console: whether games import these two functions; what attributes they
register (the log prints them); whether the payload's writes into display memory reach the screen;
timing. Tiled buffers would need the console's swizzle pattern (and games flipping through libSceAgc a
different hook); a read-only copy of one frame could establish the former.

## 2026-12-03: first console run of the screen menu, and the system layer

Console (12.40, *Days Gone*): the pad hook survived closing and restarting the game (pid 258, then
285). The screen menu stopped at `the game does not import sceVideoOutSubmitFlip`.

System layer: OnionHEN's overlay is drawn by an ELF injected with ptrace into SceShellUI, hooking its
Mono code (github.com/aydencharles/onionHEN, docs/arch.md; GPL-3.0; 12.40 not named for the bar). No
source was found for a plain payload drawing over a game without that. Injecting into SceShellUI was
not attempted.

PRX route: a flip queued in a command buffer (`sceGnmSubmitAndFlipCommandBuffers`,
`sceAgcDcbSetFlip`) is called before the GPU has drawn the frame, so drawing at that call would be
overwritten; those are only reported. A tiled layout was not implemented: no verified pattern for this
console's buffers, and PS4-style and PS5 buffers differ. Instead the imports are now searched for in
libSceGnmDriver, libSceAgcDriver and libSceAgc too, PS4-style registrations are watched, and a
read-only copy of a registered buffer is saved when the menu is asked for and cannot be drawn. With
such a copy the layout can be derived and checked on a PC; showing the menu then still needs a moment
to write into a frame (for instance the buffer on screen right after its flip).

## 2026-12-03: ps5-mvfg read; the pad hook's stall; tiled buffers

ps5-mvfg (github.com/Swordpdf/ps5-mvfg, commit cf83a59, GPL-3.0-or-later; read only, clone deleted).
Its in-game menu works because it runs inside the game, for one title (PPSA38500) at fixed addresses:
a launch-time injector routes the game's `sceVideoOutRegisterBuffers2` import (eboot GOT) through a
blob that registers extra display buffers next to the game's; a loader swaps the
`sceAgcDcbSetFlip` GOT slot to start a module in the game; that module's own present loop copies each
finished frame into its buffers on the CPU (`md_copy_frame`), blending the menu's 64 KiB tiles on the
way (64KB_R_X, 32-bit texels; texel offset in a tile = dx(x) ^ dy(y), `menu_draw.h`). Input: the
game's `scePadReadState` GOT slot (a fixed eboot offset, made writable with `mprotect` from inside)
points to a hook that calls the original, merges the handles' buttons and hands the game a neutral pad
(buttons cleared, sticks 0x80, triggers 0, `touchNum` at byte 52 = 0) while the menu is open. No
module list or import table is walked at run time; process lookup is a `sysctl` list, symbols are
resolved with `kernel_dynlib_handle`/`kernel_dynlib_dlsym`. Its notes also say that writing a game
region from outside with `kernel_proc_copyin` wedged a 13.00 console.

For AGC games (`sceAgcDcbSetFlip`), the method does not carry over to a payload outside the game:
at that call the frame is not drawn yet, and ps5-mvfg only gets a finished frame by owning the present.
Such games keep the notifications. What was taken over: the tile layout (`hud_tile_offset`, checked
on the host to map the 16384 texels of a tile one to one), so `src/video_overlay.c` now also draws
into tiled (mode 0), uncompressed 32-bit buffers of games that flip through
`sceVideoOutSubmitFlip`, one 64 KiB tile at a time; the first time, a copy of the frame is saved
(`frame.bin`) to check the layout on a PC. Not confirmed on this console's 1080p buffers.

Pad hook stall (pid 153, 17:55:03): `install()` ran on the controller thread, which is also the only
thread that acts on `POST /api/menu/toggle` (an atomic flag; no mutex is shared with the HTTP
server). A search that did not come back from the kernel therefore left the panel button waiting.
Now the search runs on its own thread and the controller thread only collects its result; after 30 s
it logs which step it is stuck at. `game_search` is limited (map entries, 256 MiB, 20 s, a cancel
flag; entries with GPU access bits 0x30 are not read; game liveness checked every 64 pages);
`game_library` stops at a repeated or misaligned record and rejects records with an unaligned base or
a size over 4 GiB. `scePadRead` is hooked as well as `scePadReadState` (every returned entry is
masked, stride 120 bytes, the PS4 `ScePadData` size; not confirmed for PS5 titles). The hook's cave
moved to 0x2800 below the end of `.eh_frame` (magic CATPAD3); a CATPAD1/2 hook from an older payload
is given back first.

## 2026-12-03 18:45: the whole payload stopped; the SDK's kernel access is not thread-safe

Console log: the build above started at 18:44:49, the pad hook's search started at 18:45:19, and
nothing was logged after that (not even the 30 s stall line from the controller thread); port 8083
accepted connections but never answered. klog: two unnamed threads at priority 767 (our controller
thread's) at ~90% CPU, and `SCE_LNC_EVENT_APP_KILL_END` for the game blocked for 40 s.

Cause: the payload SDK's `kernel_copyin`/`kernel_copyout` (crt kernel.c) re-point one process-wide pipe
and socket pair at the target address for every copy, with no lock. The screen menu's thread, the
controller thread and the search thread copied at the same time. The same race fits 17:55 (pid 153);
moving the search to a third thread made it more likely. Fix: `src/kernel_lock.c` puts every
`kernel_*` call of the payload's sources behind one recursive mutex, via `-Wl,--wrap=` in the
Makefile (`source_capture.c` included, unchanged). The disassembly shows `game_read`/`game_write`/
`game_library` going through `__wrap_*`. A racing copy may have written to a wrong kernel address, so
the console was restarted before the next run.

## 2026-12-07: an overlay for any game, through SceShellUI (probe built, not run)

LPZ Framegen (c9de5de) and the main menu of GTA6-FM (a236d2c) draw inside one particular game. GTA6-FM
also has a panel made of the shell's own widgets inside `SceShellUI` (`src/svc/`), which does not depend
on how the game presents; that repository has no licence, so nothing was copied from it.

`tools/overlay_probe` tries that route on 12.40: `make overlay-probe` builds `ps5-overlay-check.elf`
(finds `SceShellUI` and the functions, reads only) and `ps5-overlay-probe.elf` (maps `box.c` into
`SceShellUI`, shows a panel in the `Game` scene for 10 s, removes it). It attaches with ptrace
(`pt.c` from ps5-payload-dev/elfldr, GPL-3.0-or-later), starts one thread, and switches off
`Diagnostics.CheckRunningOnMainThread` while the box exists. The widgets are touched from a thread
that is not the UI thread: a crash or a frozen interface is possible. The code's logic runs on Linux
against a pretend Mono (`tests/test_overlay_probe.py`). Open on the console: whether the functions and
classes exist, whether the box appears over a game, and whether the clip recording contains it.

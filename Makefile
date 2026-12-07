# ProsperoCast
#   make          PS5 payload (needs PS5_PAYLOAD_SDK with the OpenSSL port)
#   make dump     one-shot diagnostic that copies capture modules out of system processes
#   make shm-dump one-shot read-only snapshot of the capture shared memory
#   make shm-watch  read-only follower of the capture rings (90 s)
#   make host     Linux build of the same daemon (needs system OpenSSL)
#   make host-hevc  Linux daemon that replays an HEVC file (PS5STREAM_HEVC_FILE)
#   make test     host end-to-end tests (needs python3, ffmpeg, openssl)
#   make overlay        ProsperoCast in-game HUD overlay for SceShellUI (tools/shell_overlay)
#   make overlay-probe  one-shot test of drawing from SceShellUI (tools/overlay_probe)
#   make check    strings audit of the payload
#   make deploy   PS5_HOST=<console address>
PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
SDK_CC    := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
SDK_LIBS  := $(PS5_PAYLOAD_SDK)/target/user/homebrew
CA_BUNDLE ?= $(SDK_LIBS)/etc/ca-bundle.crt

HOST_CC ?= cc
CFLAGS  := -O2 -std=gnu11 -Wall -Wextra -Werror
SOURCES := src/main.c src/log.c src/json.c src/config.c src/net.c src/rtmp.c src/webm.c src/dash.c \
           src/https.c src/youtube.c src/trust.c src/source_test.c src/stream.c src/probe.c src/http.c src/pad_hotkey.c src/menu.c
HEADERS := src/app.h src/dash.h src/media.h src/net.h src/rtmp.h src/source.h src/stream.h src/webm.h src/https.h src/youtube.h src/pad_hotkey.h src/menu.h
PAGES   := build/ui.h build/overlay.h build/qr.h
ELF     := prospero-cast.elf
HOST    := build/prospero-cast-host
HOSTHEVC := build/prospero-cast-host-hevc

DUMP    := ps5-capture-dump.elf
SHMDUMP := ps5-shm-dump.elf
SHMWATCH := ps5-shm-watch.elf
OVERLAY := ps5-overlay.elf

.PHONY: overlay overlay-probe all dump shm-dump shm-watch host host-hevc test check deploy clean
all: $(ELF) $(OVERLAY) $(DUMP) $(SHMDUMP) $(SHMWATCH)
dump: $(DUMP)
$(DUMP): tools/capture_dump.c
	$(SDK_CC) $(CFLAGS) -o $@ tools/capture_dump.c -lkernel
shm-dump: $(SHMDUMP)
$(SHMDUMP): tools/shm_dump.c
	$(SDK_CC) $(CFLAGS) -o $@ tools/shm_dump.c -lkernel
shm-watch: $(SHMWATCH)
$(SHMWATCH): tools/shm_watch.c src/shm_ring.h
	$(SDK_CC) $(CFLAGS) -o $@ tools/shm_watch.c -lkernel -lpthread
host: $(HOST)

# The box's code is a flat blob without libraries, to be copied into SceShellUI as it is.
OP := tools/overlay_probe
BLOB_CFLAGS := $(CFLAGS) -DBOX_BLOB -ffreestanding -fno-builtin -fPIE -fno-stack-protector -fno-jump-tables \
               -fno-asynchronous-unwind-tables -mno-red-zone
build/box.o: $(OP)/box.c $(OP)/box.h | build
	$(SDK_CC) $(BLOB_CFLAGS) -c -o $@ $(OP)/box.c
build/box.elf: build/box.o $(OP)/box.ld
	ld.lld -pie --no-dynamic-linker -z norelro -T $(OP)/box.ld -o $@ build/box.o
build/box.bin: build/box.elf
	llvm-objcopy -O binary --only-section=.text $< $@
build/box_blob.h: build/box.bin tools/embed.py
	python3 tools/embed.py build/box.bin $@ box_blob
OP_SOURCES := $(OP)/probe.c $(OP)/pt.c
ps5-overlay-check.elf: $(OP_SOURCES) $(OP)/box.h $(OP)/pt.h build/box_blob.h
	$(SDK_CC) $(CFLAGS) -Wno-unused-function -Ibuild -DCHECK_ONLY -o $@ $(OP_SOURCES) -lkernel
ps5-overlay-probe.elf: $(OP_SOURCES) $(OP)/box.h $(OP)/pt.h build/box_blob.h
	$(SDK_CC) $(CFLAGS) -Ibuild -o $@ $(OP_SOURCES) -lkernel
overlay-probe: ps5-overlay-check.elf ps5-overlay-probe.elf

# Full ProsperoCast in-game HUD overlay injected into SceShellUI (Mono PUI).
SO := tools/shell_overlay
OV_BLOB_CFLAGS := $(CFLAGS) -DOVERLAY_BLOB -ffreestanding -fno-builtin -fPIE -fno-stack-protector -fno-jump-tables \
                  -fno-asynchronous-unwind-tables -mno-red-zone
build/overlay_blob.o: $(SO)/overlay_blob.c $(SO)/overlay.h | build
	$(SDK_CC) $(OV_BLOB_CFLAGS) -c -o $@ $(SO)/overlay_blob.c
build/overlay_blob.elf: build/overlay_blob.o $(SO)/overlay.ld
	ld.lld -pie --no-dynamic-linker -z norelro -T $(SO)/overlay.ld -o $@ build/overlay_blob.o
build/overlay_blob.bin: build/overlay_blob.elf
	llvm-objcopy -O binary --only-section=.text $< $@
build/overlay_blob.h: build/overlay_blob.bin tools/embed.py
	python3 tools/embed.py build/overlay_blob.bin $@ overlay_blob
$(OVERLAY): $(SO)/loader.c $(SO)/hud_gfx.c $(SO)/hud_gfx.h $(OP)/pt.c $(OP)/pt.h $(SO)/overlay.h build/overlay_blob.h
	$(SDK_CC) $(CFLAGS) -Ibuild -o $@ $(SO)/loader.c $(SO)/hud_gfx.c $(OP)/pt.c -lkernel -lScePad -lSceUserService
overlay: $(OVERLAY)

build:
	mkdir -p build
build/ui.h: src/ui.html tools/embed.py | build
	python3 tools/embed.py src/ui.html $@ ui_html
build/overlay.h: src/overlay.html tools/embed.py | build
	python3 tools/embed.py src/overlay.html $@ overlay_html
build/qr.h: src/qr.js tools/embed.py | build
	python3 tools/embed.py src/qr.js $@ qr_js
build/ca.h: $(CA_BUNDLE) tools/embed.py | build
	python3 tools/embed.py $(CA_BUNDLE) $@ ca_bundle

# The SDK's kernel memory access is not safe from two threads at once (src/kernel_lock.c).
KERNEL_LOCKED := kernel_get_fw_version kernel_copyin kernel_copyout kernel_get_proc kernel_proc_copyin \
                 kernel_proc_copyout kernel_get_vmem_protection kernel_mprotect kernel_dynlib_handle \
                 kernel_dynlib_dlsym kernel_dynlib_mapbase_addr
KERNEL_WRAP := $(foreach f,$(KERNEL_LOCKED),-Wl,--wrap=$(f))

$(ELF): $(SOURCES) src/source_capture.c src/shell_overlay.c src/shell_overlay.h $(SO)/hud_gfx.c $(SO)/hud_gfx.h $(OP)/pt.c $(OP)/pt.h src/kernel_lock.c src/shm_ring.h $(HEADERS) $(PAGES) build/ca.h build/overlay_blob.h
	$(SDK_CC) $(CFLAGS) -Ibuild -I$(SDK_LIBS)/include $(KERNEL_WRAP) -o $@ $(SOURCES) src/source_capture.c src/shell_overlay.c $(SO)/hud_gfx.c $(OP)/pt.c src/kernel_lock.c \
		$(SDK_LIBS)/lib/libssl.a $(SDK_LIBS)/lib/libcrypto.a -lkernel -lSceUserService -lpthread -ldl

$(HOST): $(SOURCES) src/media_file.c $(HEADERS) $(PAGES)
	$(HOST_CC) $(CFLAGS) -D_GNU_SOURCE -Ibuild -o $@ $(SOURCES) src/media_file.c -lssl -lcrypto -pthread -ldl

host-hevc: $(HOSTHEVC)
$(HOSTHEVC): $(SOURCES) src/media_none.c src/source_file.c src/hevc.c src/hevc.h $(HEADERS) $(PAGES)
	$(HOST_CC) $(CFLAGS) -D_GNU_SOURCE -Ibuild -o $@ $(filter-out src/source_test.c,$(SOURCES)) \
		src/media_none.c src/source_file.c src/hevc.c -lssl -lcrypto -pthread -ldl

test: $(HOST) $(HOSTHEVC)
	python3 -m unittest discover -s tests -v
check: $(ELF) $(OVERLAY) $(DUMP) $(SHMDUMP) $(SHMWATCH)
	python3 tools/check_strings.py $(ELF)
	python3 tools/check_strings.py $(OVERLAY)
	python3 tools/check_strings.py $(DUMP)
	python3 tools/check_strings.py $(SHMDUMP)
	python3 tools/check_strings.py $(SHMWATCH)
deploy: $(ELF)
	@test -n "$(PS5_HOST)" || { echo "Set PS5_HOST"; exit 1; }
	$(PS5_PAYLOAD_SDK)/bin/prospero-deploy -h $(PS5_HOST) -p 9021 $(ELF)
clean:
	rm -rf build $(ELF) ps5-youtube-stream.elf $(OVERLAY) $(DUMP) $(SHMDUMP) $(SHMWATCH) ps5-overlay-check.elf ps5-overlay-probe.elf

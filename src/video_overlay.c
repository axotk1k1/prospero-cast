/* The import entries of the video functions are looked for in the game's main module and in
 * its graphics libraries, and those found are routed through instructions in the code cave:
 *   sceVideoOutRegisterBuffers and ...2 are only watched: the arguments are copied.
 *   sceVideoOutSubmitFlip, while the menu is shown, announces the buffer about to be shown
 *   and waits, never longer than a set time, until the payload has drawn into it.
 * Games that flip from their command buffers (sceGnmSubmitAndFlipCommandBuffers,
 * sceAgcDcbSetFlip) are reported only: when the CPU calls these, the frame is not drawn yet.
 * ps5-mvfg (github.com/Swordpdf/ps5-mvfg) does draw over such a game, but from inside it: a
 * module loaded into the game takes over its sceAgcDcbSetFlip entry and its own present loop
 * copies every finished frame into extra display buffers it registered alongside the game's,
 * blending its menu on the way. That needs per-title addresses and code running in the game,
 * which a payload outside the game does not have; such games keep the notifications.
 * Linear buffers are blended row by row; tiled ones (mode 0) a 64 KiB tile at a time, in the
 * 64KB_R_X layout ps5-mvfg uses (hud.h), a copy of one frame being kept first so that the
 * layout can be checked away from the console.
 * The structures' layout is the one the Kyty emulator implements; it has not been confirmed
 * on a console, so a buffer is written to only if every field says what is expected and the
 * game's memory map has the whole buffer readable and writable. */
#include "video_overlay.h"
#include "app.h"
#include "game.h"
#include <pthread.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>

#ifndef KERN_PROC_VMMAP
#define KERN_PROC_VMMAP 32
#endif
#define MAGIC 0x32444956544143u /* "CATVID2" */
#define CAVE_BELOW 0x2400       /* below the controller's cave */
#define CAVE_BYTES 0x380
#define BOX_AT 0x200
#define BUFFERS 16
#define TILING_TILED 0          /* the console's tiled layout (64KB_R_X for 32-bit pixels) */
#define TILING_LINEAR 1
#define FORMAT_BGRA 0x8000000000000000ull
#define FORMAT_RGBA 0x8000000022000000ull
#define SEARCH_MS 250           /* buffers are registered early in a game's life */
#define AGAIN_MS 2000           /* between searches of the game's data, which cost more */
#define GIVE_UP_MS 20000
#define WANT_FLIPS 120          /* the waiting runs out by itself without renewal */
#define WAIT_US 8000            /* the longest a flip is held */
#define SLOW_LIMIT 30
#define QUIET_MS 500
#define CAPTURE_MAX (48u << 20)
#define CHUNK 0x10000

struct attribute { /* SceVideoOutBufferAttribute2 */
    uint32_t reserved0, tiling, aspect, width, height, pitch;
    uint64_t option, format, clear;
    uint32_t dcc, pad;
    uint64_t reserved1[3];
};
struct box {
    uint64_t magic, register_original, flip_original, wait_ticks, metadata;
    int32_t want, index;
    uint32_t request, done, flips, registrations, start, count;
    struct attribute attribute;
    uint64_t buffer[BUFFERS];
    uint32_t version, pad; /* of the registration call: 1 (PS4 style) or 2 */
    uint64_t register1_original;
};
#define AT(field) "(video_code + 0x200 + " field ")(%rip)"
_Static_assert(offsetof(struct box, flip_original) == 16 && offsetof(struct box, wait_ticks) == 24 &&
               offsetof(struct box, metadata) == 32 && offsetof(struct box, want) == 40 &&
               offsetof(struct box, index) == 44 && offsetof(struct box, request) == 48 &&
               offsetof(struct box, done) == 52 && offsetof(struct box, flips) == 56 &&
               offsetof(struct box, registrations) == 60 && offsetof(struct box, start) == 64 &&
               offsetof(struct box, count) == 68 && offsetof(struct box, attribute) == 72 &&
               offsetof(struct box, buffer) == 152 && offsetof(struct box, version) == 280 &&
               offsetof(struct box, register1_original) == 288 && sizeof(struct attribute) == 80, "the instructions' offsets");
_Static_assert(BOX_AT + sizeof(struct box) <= CAVE_BYTES && CAVE_BYTES <= GAME_WRITE_MAX, "the cave");

__asm__(".pushsection .rodata\n"
        ".globl video_code\n"
        ".globl video_code_flip\n"
        ".globl video_code_register1\n"
        ".globl video_code_end\n"
        ".balign 16\n"
        /* (handle, set, first, buffers, count, attribute, category, option) */
        "video_code:\n"
        "  testq %r9, %r9\n"
        "  je 3f\n"
        "  testq %rcx, %rcx\n"
        "  je 3f\n"
        "  pushq %rdi\n"
        "  pushq %rsi\n"
        "  pushq %rcx\n"
        "  leaq " AT("72") ", %rdi\n"
        "  movq %r9, %rsi\n"
        "  movl $80, %ecx\n"
        "  rep movsb\n"
        "  movq (%rsp), %rsi\n"
        "  leaq " AT("152") ", %rdi\n"
        "  movl %r8d, %ecx\n"
        "  cmpl $16, %ecx\n"
        "  jbe 1f\n"
        "  movl $16, %ecx\n"
        "1:\n"
        "  xorl %eax, %eax\n"
        "4:\n"
        "  testl %ecx, %ecx\n"
        "  je 2f\n"
        "  movq (%rsi), %r10\n"
        "  movq %r10, (%rdi)\n"
        "  orq 8(%rsi), %rax\n"
        "  addq $32, %rsi\n"
        "  addq $8, %rdi\n"
        "  decl %ecx\n"
        "  jmp 4b\n"
        "2:\n"
        "  movq %rax, " AT("32") "\n"
        "  movl %edx, " AT("64") "\n"
        "  movl %r8d, " AT("68") "\n"
        "  movl $2, " AT("280") "\n"
        "  lock incl " AT("60") "\n"
        "  popq %rcx\n"
        "  popq %rsi\n"
        "  popq %rdi\n"
        "3:\n"
        "  jmpq *" AT("8") "\n"
        ".balign 16\n"
        /* (handle, index, mode, argument) */
        "video_code_flip:\n"
        "  lock incl " AT("56") "\n"
        "  cmpl $0, " AT("40") "\n"
        "  jle 7f\n"
        "  lock decl " AT("40") "\n"
        "  pushq %rdx\n"
        "  movl %esi, " AT("44") "\n"
        "  movl " AT("48") ", %r8d\n"
        "  incl %r8d\n"
        "  movl %r8d, " AT("48") "\n"
        "  rdtsc\n"
        "  shlq $32, %rdx\n"
        "  orq %rdx, %rax\n"
        "  addq " AT("24") ", %rax\n"
        "  movq %rax, %r9\n"
        "5:\n"
        "  cmpl " AT("52") ", %r8d\n"
        "  je 6f\n"
        "  pause\n"
        "  rdtsc\n"
        "  shlq $32, %rdx\n"
        "  orq %rdx, %rax\n"
        "  cmpq %r9, %rax\n"
        "  jb 5b\n"
        "6:\n"
        "  popq %rdx\n"
        "7:\n"
        "  jmpq *" AT("16") "\n"
        ".balign 16\n"
        /* (handle, first, addresses, count, attribute): 40 bytes of attribute, plain pointers */
        "video_code_register1:\n"
        "  testq %r8, %r8\n"
        "  je 13f\n"
        "  testq %rdx, %rdx\n"
        "  je 13f\n"
        "  pushq %rdi\n"
        "  pushq %rsi\n"
        "  pushq %rcx\n"
        "  movl %esi, " AT("64") "\n"
        "  movl %ecx, " AT("68") "\n"
        "  leaq " AT("72") ", %rdi\n"
        "  movq %r8, %rsi\n"
        "  movl $40, %ecx\n"
        "  rep movsb\n"
        "  movq %rdx, %rsi\n"
        "  leaq " AT("152") ", %rdi\n"
        "  movq (%rsp), %rcx\n"
        "  cmpl $16, %ecx\n"
        "  jbe 11f\n"
        "  movl $16, %ecx\n"
        "11:\n"
        "  movl %ecx, %ecx\n"
        "  rep movsq\n"
        "  movq $0, " AT("32") "\n"
        "  movl $1, " AT("280") "\n"
        "  lock incl " AT("60") "\n"
        "  popq %rcx\n"
        "  popq %rsi\n"
        "  popq %rdi\n"
        "13:\n"
        "  jmpq *" AT("288") "\n"
        "video_code_end:\n"
        ".popsection\n");
extern const uint8_t video_code[], video_code_flip[], video_code_register1[], video_code_end[];

enum { FLIP, REGISTER2, REGISTER1, HOOKED, GNM_FLIP = HOOKED, AGC_FLIP, WANTED };
static const struct { const char *library, *name; } WANT[WANTED] = {
    {"libSceVideoOut.sprx", "sceVideoOutSubmitFlip"},
    {"libSceVideoOut.sprx", "sceVideoOutRegisterBuffers2"},
    {"libSceVideoOut.sprx", "sceVideoOutRegisterBuffers"},
    {"libSceGnmDriver.sprx", "sceGnmSubmitAndFlipCommandBuffers"},
    {"libSceAgc.sprx", "sceAgcDcbSetFlip"},
};
/* Where their entries are looked for; NULL is the game itself. */
static const char *const SEARCHED[] = {NULL, "libSceGnmDriver.sprx", "libSceAgcDriver.sprx", "libSceAgc.sprx"};

static struct {
    pid_t pid, refused;
    int installed, slots[HOOKED], captured;
    uint64_t cave, slot[HOOKED][GAME_SLOTS], original[HOOKED];
    int64_t found_at, looked_at, flipped_at;
    uint32_t flips, registrations, done;
    int slow, off;       /* off: this game's picture is left alone */
    uint64_t checked[BUFFERS];
    const char *told;
} v;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static struct hud model;
static int shown, changed;
static atomic_int stopping, able;
static pthread_t thread;
static int running;
static uint32_t picture[HUD_WIDTH * HUD_HEIGHT];
static char folder[512];

static int64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
static uint64_t ticks(void) {
    uint32_t low, high;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    return (uint64_t)high << 32 | low;
}
static uint64_t wait_ticks(void) {
    int64_t t = now_us();
    uint64_t from = ticks();
    usleep(10000);
    uint64_t passed = ticks() - from;
    int64_t us = now_us() - t;
    return us > 0 ? passed * WAIT_US / (uint64_t)us : 0;
}
static void tell(const char *why) {
    if (why != v.told) log_line("screen menu: %s", v.told = why);
}

/* How much from `from` on, up to n, the game's map has with these protection bits. */
static uint64_t mapped(pid_t pid, uint64_t from, uint64_t n, int bits) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return 0;
    size += size / 3;
    char *raw = malloc(size);
    uint64_t covered = from;
    if (raw && !sysctl(mib, 4, raw, &size, NULL, 0))
        for (size_t at = 0; covered < from + n && at + sizeof(int) <= size;) {
            struct kinfo_vmentry e;
            int length;
            memcpy(&length, raw + at, sizeof length);
            if (length <= 0 || at + (size_t)length > size) break;
            memset(&e, 0, sizeof e);
            memcpy(&e, raw + at, (size_t)length < sizeof e ? (size_t)length : sizeof e);
            at += (size_t)length;
            if (e.kve_start <= covered && e.kve_end > covered && (e.kve_protection & bits) == bits) covered = e.kve_end;
        }
    free(raw);
    return covered - from < n ? covered - from : n;
}
static int writable(pid_t pid, uint64_t from, uint64_t n) { return mapped(pid, from, n, 3) == n; }

/* NULL when the registered buffers may be drawn into; otherwise why not. */
static const char *judge(const struct box *b, uint32_t *pitch, int *rgba, int *tiled) {
    const struct attribute *a = &b->attribute;
    if (!b->registrations) return "the game registered its buffers before the hook (start the payload first)";
    if (b->version != 2) return "PS4-style buffers: not drawn into";
    if (a->tiling != TILING_LINEAR && a->tiling != TILING_TILED) return "unknown buffer layout: not drawn into";
    *tiled = a->tiling == TILING_TILED;
    if (b->metadata || a->dcc) return "the game's buffers are compressed: not drawn into";
    if (a->format != FORMAT_BGRA && a->format != FORMAT_RGBA) return "unknown pixel format: not drawn into";
    if (a->width < 1280 || a->width > 3840 || a->height < 720 || a->height > 2160) return "unexpected size";
    *pitch = a->pitch ? a->pitch : a->width;
    if (*tiled) *pitch = (*pitch + HUD_TILE - 1) / HUD_TILE * HUD_TILE; /* whole tiles to a row */
    if (*pitch < a->width || *pitch > 4096 || *pitch % 64) return "unexpected line length";
    if (!b->count || b->count > BUFFERS || b->start >= BUFFERS) return "unexpected number of buffers";
    *rgba = a->format == FORMAT_RGBA;
    return NULL;
}

/* The bytes one buffer takes. */
static uint64_t buffer_bytes(const struct attribute *a, uint32_t pitch, int tiled) {
    if (!tiled) return (uint64_t)pitch * a->height * 4;
    return (uint64_t)(pitch / HUD_TILE) * ((a->height + HUD_TILE - 1) / HUD_TILE) * HUD_TILE_BYTES;
}

/* The picture into the tiles it covers: each tile read whole, blended, written back whole. */
static int draw_tiled(uint64_t base, uint32_t pitch, uint32_t x0, uint32_t y0, int rgba) {
    static uint8_t tile[HUD_TILE_BYTES];
    uint32_t per_row = pitch / HUD_TILE;
    for (uint32_t ty = y0 / HUD_TILE; ty <= (y0 + HUD_HEIGHT - 1) / HUD_TILE; ty++) {
        if (game_gone(v.pid)) return -1;
        for (uint32_t tx = x0 / HUD_TILE; tx <= (x0 + HUD_WIDTH - 1) / HUD_TILE; tx++) {
            uint64_t at = base + ((uint64_t)ty * per_row + tx) * HUD_TILE_BYTES;
            if (game_read(v.pid, at, tile, sizeof tile)) return -1;
            int touched = 0;
            for (uint32_t j = 0; j < HUD_TILE; j++) {
                uint32_t y = ty * HUD_TILE + j;
                if (y < y0 || y >= y0 + HUD_HEIGHT) continue;
                for (uint32_t i = 0; i < HUD_TILE; i++) {
                    uint32_t x = tx * HUD_TILE + i;
                    if (x < x0 || x >= x0 + HUD_WIDTH) continue;
                    const uint32_t *p = picture + (y - y0) * HUD_WIDTH + (x - x0);
                    if (!(*p >> 24)) continue;
                    hud_blend((uint32_t *)(tile + hud_tile_offset(i, j)), p, 1, rgba);
                    touched = 1;
                }
            }
            if (touched && kernel_proc_copyin(v.pid, tile, (intptr_t)at, sizeof tile)) return -1;
        }
    }
    return 0;
}

/* Blends the picture into the lower middle of one buffer. 0 on success. */
static int draw(const struct box *b) {
    uint32_t pitch;
    int rgba, tiled;
    if (judge(b, &pitch, &rgba, &tiled) || b->index < (int)b->start || b->index >= (int)(b->start + b->count)) return -1;
    int slot = b->index - (int)b->start;
    uint64_t base = b->buffer[slot], bytes = buffer_bytes(&b->attribute, pitch, tiled);
    if (!base || (base & 0xfff)) return -1;
    if (v.checked[slot] != base) {
        if (!writable(v.pid, base, bytes)) { tell("the buffer is not writable memory of the game"); return -1; }
        v.checked[slot] = base;
    }
    uint32_t x = (b->attribute.width - HUD_WIDTH) / 2, y = b->attribute.height - HUD_HEIGHT - 48;
    if (tiled) return draw_tiled(base, pitch, x, y, rgba);
    static uint32_t line[HUD_WIDTH];
    for (int row = 0; row < HUD_HEIGHT; row++) {
        uint64_t at = base + ((uint64_t)(y + (uint32_t)row) * pitch + x) * 4;
        if (!(row & 31) && game_gone(v.pid)) return -1;
        if (game_read(v.pid, at, line, sizeof line)) return -1;
        hud_blend(line, picture + row * HUD_WIDTH, HUD_WIDTH, rgba);
        if (kernel_proc_copyin(v.pid, line, (intptr_t)at, sizeof line)) return -1;
    }
    return 0;
}

/* A copy of the first registered buffer, reading only, for finding out its layout away from
 * the console: frame.bin and, beside it, frame.txt with what the game said about it. */
static void capture(const struct box *b) {
    const struct attribute *a = &b->attribute;
    const uint32_t *old = (const uint32_t *)a; /* PS4 style: format, tiling, aspect, width, height, pitch */
    uint32_t width = b->version == 1 ? old[3] : a->width, height = b->version == 1 ? old[4] : a->height;
    uint64_t base = b->buffer[0];
    if (!*folder) return;
    if (width < 640 || width > 3840 || height < 360 || height > 2160 || !base) {
        tell("no copy: the registration makes no sense");
        return;
    }
    uint64_t size = (uint64_t)((width + 127) & ~127u) * ((height + 127) & ~127u) * 4;
    if (size > CAPTURE_MAX) size = CAPTURE_MAX;
    size = mapped(v.pid, base, size, 1);
    if (size < (uint64_t)width * height * 4) {
        tell("no copy: the buffer is not readable memory of the game");
        return;
    }
    char path[600];
    snprintf(path, sizeof path, "%s/frame.bin", folder);
    uint8_t *chunk = malloc(CHUNK);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    uint64_t done = 0;
    while (chunk && fd >= 0 && done < size) {
        size_t n = size - done < CHUNK ? (size_t)(size - done) : CHUNK;
        if (game_gone(v.pid) || game_read(v.pid, base + done, chunk, n) || write(fd, chunk, n) != (ssize_t)n) break;
        done += n;
    }
    if (fd >= 0) close(fd);
    free(chunk);
    snprintf(path, sizeof path, "%s/frame.txt", folder);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "registration %u\nsize %ux%u\nbytes %llu\naddress 0x%llx\nattribute", b->version, width, height,
                (unsigned long long)done, (unsigned long long)base);
        for (size_t i = 0; i < sizeof *a; i++) fprintf(f, " %02x", ((const uint8_t *)a)[i]);
        fputc('\n', f);
        fclose(f);
    }
    log_line("screen menu: %s of a frame buffer saved: %s/frame.bin (%llu bytes, %ux%u)",
             done == size ? "a copy" : "part of a copy", folder, (unsigned long long)done, width, height);
}

static int restore(uint64_t *slot, int n, uint64_t original, uint64_t ours) {
    int failed = 0;
    for (int i = 0; i < n; i++) {
        uint64_t now = 0;
        if (!game_read(v.pid, slot[i], &now, sizeof now) && now == ours)
            failed |= game_write(v.pid, slot[i], &original, sizeof original);
    }
    return failed;
}
static uint64_t entry(uint64_t cave, int which) {
    return which == FLIP ? cave + (uint64_t)(video_code_flip - video_code)
         : which == REGISTER1 ? cave + (uint64_t)(video_code_register1 - video_code) : cave;
}
static void remove_hooks(void) {
    if (v.installed && !game_gone(v.pid)) {
        int32_t none = 0;
        (void)game_write(v.pid, v.cave + BOX_AT + offsetof(struct box, want), &none, sizeof none);
        int failed = 0;
        for (int i = 0; i < HOOKED; i++) failed |= restore(v.slot[i], v.slots[i], v.original[i], entry(v.cave, i));
        log_line("screen menu: %s", failed ? "hooks could not be removed; they pass calls through" : "hooks removed");
    }
    v.installed = 0;
    v.pid = 0;
    atomic_store(&able, 0);
}

static const char NOT_LOADED[] = "the game has not loaded libSceVideoOut";

/* Looks for the entries of `wanted` in the game and its graphics libraries, says what is
 * where, and keeps for each function the first module that imports it. */
static void search(pid_t pid, const uint64_t *wanted) {
    memset(v.slots, 0, sizeof v.slots);
    for (size_t i = 0; i < sizeof SEARCHED / sizeof *SEARCHED; i++) {
        uint32_t handle = 0;
        struct game_module m;
        if (SEARCHED[i] && kernel_dynlib_handle(pid, SEARCHED[i], &handle)) continue;
        if (game_library(pid, handle, &m)) continue;
        uint64_t places[WANTED][GAME_SLOTS];
        int found[WANTED];
        if (game_search(pid, &m, wanted, WANTED, places, found, &stopping)) continue;
        for (int w = 0; w < WANTED; w++) {
            if (!found[w]) continue;
            log_line("screen menu: %s imports %s (%d)", SEARCHED[i] ? SEARCHED[i] : "the game", WANT[w].name, found[w]);
            if (w < HOOKED && !v.slots[w] && found[w] <= GAME_SLOTS) {
                v.slots[w] = found[w];
                memcpy(v.slot[w], places[w], sizeof places[w]);
            }
        }
    }
}

/* NULL on success. */
static const char *install(pid_t pid) {
    uint64_t wanted[WANTED] = {0};
    uint32_t library = 0;
    if (kernel_dynlib_handle(pid, "libSceVideoOut.sprx", &library)) return NOT_LOADED;
    for (int i = 0; i < WANTED; i++)
        if (!kernel_dynlib_handle(pid, WANT[i].library, &library))
            wanted[i] = (uint64_t)kernel_dynlib_dlsym(pid, library, WANT[i].name);
    struct game_module m;
    if (game_module(pid, &m)) return "the game's module record is not as expected";
    uint64_t cave = (m.eh_frame + m.eh_frame_size - CAVE_BELOW) & ~15ull;
    struct box old;
    uint64_t original[HOOKED] = {wanted[FLIP], wanted[REGISTER2], wanted[REGISTER1]};
    /* Hooks that an earlier copy of the payload left in place are found by their own
     * addresses; a cave whose entries have been given back is simply used again. */
    int adopted = 0;
    if (!game_read(pid, cave + BOX_AT, &old, sizeof old) && old.magic == MAGIC) {
        uint64_t ours[WANTED];
        memcpy(ours, wanted, sizeof ours);
        for (int i = 0; i < HOOKED; i++) ours[i] = entry(cave, i);
        search(pid, ours);
        adopted = v.slots[REGISTER2] || v.slots[REGISTER1];
        if (adopted) {
            original[FLIP] = old.flip_original;
            original[REGISTER2] = old.register_original;
            original[REGISTER1] = old.register1_original;
        }
    }
    if (!adopted) search(pid, wanted);
    if (!v.slots[REGISTER2] && !v.slots[REGISTER1])
        return "no import of a buffer registration was found: the buffers stay unknown";
    v.cave = cave;
    memcpy(v.original, original, sizeof original);
    if (adopted) {
        log_line("screen menu: hooks of an earlier copy taken over");
        return NULL;
    }
    uint8_t image[CAVE_BYTES] = {0};
    size_t code = (size_t)(video_code_end - video_code);
    if (code > BOX_AT) return "internal: the instructions do not fit";
    memcpy(image, video_code, code);
    struct box b = {.magic = MAGIC, .register_original = original[REGISTER2], .register1_original = original[REGISTER1],
                    .flip_original = original[FLIP], .wait_ticks = wait_ticks()};
    if (!b.wait_ticks) return "no clock";
    memcpy(image + BOX_AT, &b, sizeof b);
    intptr_t page = (intptr_t)(cave & ~(GAME_PAGE - 1));
    size_t span = (size_t)(((cave + CAVE_BYTES + GAME_PAGE - 1) & ~(GAME_PAGE - 1)) - (uint64_t)page);
    if (game_gone(pid)) return "the game is closing";
    if (kernel_mprotect(pid, page, span, PROT_READ | PROT_WRITE | PROT_EXEC) ||
        (kernel_get_vmem_protection(pid, page, span) & 7) != 7) return "the code area cannot be made writable";
    if (game_write(pid, cave, image, sizeof image)) return "the code area could not be written";
    for (int i = HOOKED - 1; i >= 0; i--) {
        uint64_t to = entry(cave, i);
        for (int s = 0; s < v.slots[i]; s++)
            if (game_write(pid, v.slot[i][s], &to, sizeof to)) {
                for (int u = 0; u < HOOKED; u++) (void)restore(v.slot[u], v.slots[u], original[u], entry(cave, u));
                return "an import entry could not be written";
            }
    }
    log_line("screen menu: watching the game's video output (pid %d)%s", (int)pid,
             v.slots[FLIP] ? ""
                           : "; its flips do not pass sceVideoOutSubmitFlip (a flip queued with sceAgcDcbSetFlip "
                             "cannot be drawn into from outside the game), so the menu stays in notifications");
    return NULL;
}

/* One step; returns the microseconds to sleep before the next. */
static int step(int enabled, int64_t now) {
    if (!enabled) {
        remove_hooks();
        v.refused = 0;
        return 200000;
    }
    if (v.pid && game_gone(v.pid)) {
        log_line("screen menu: the game has closed");
        v.installed = 0;
        v.pid = v.refused = 0;
        atomic_store(&able, 0);
    }
    if (!v.pid) {
        if (v.refused && game_gone(v.refused)) v.refused = 0;
        pid_t pid = game_find(v.refused);
        if (!pid) return SEARCH_MS * 1000;
        pid_t refused = v.refused;
        memset(&v, 0, sizeof v);
        v.refused = refused;
        v.pid = pid;
        v.found_at = now;
    }
    if (!v.installed) {
        const char *why = install(v.pid);
        if (why) {
            if (now - v.found_at < GIVE_UP_MS * 1000) /* it may still be loading */
                return (why == NOT_LOADED ? SEARCH_MS : AGAIN_MS) * 1000;
            tell(why);
            v.refused = v.pid;
            v.pid = 0;
        } else v.installed = 1;
        return SEARCH_MS * 1000;
    }
    struct box b;
    if (game_read(v.pid, v.cave + BOX_AT, &b, sizeof b) || b.magic != MAGIC) return SEARCH_MS * 1000;
    if (b.flips != v.flips) {
        v.flips = b.flips;
        v.flipped_at = now;
    }
    if (b.registrations != v.registrations) {
        v.registrations = b.registrations;
        memset(v.checked, 0, sizeof v.checked);
        v.off = v.captured = 0;
        const uint32_t *old = (const uint32_t *)&b.attribute;
        if (b.version == 1)
            log_line("screen menu: buffers registered (PS4 style): %ux%u pitch %u tiling %u format 0x%x, %u buffer(s)",
                     old[3], old[4], old[5], old[1], old[0], b.count);
        else
            log_line("screen menu: buffers registered: %ux%u pitch %u tiling %u format 0x%llx dcc %u, %u buffer(s)",
                     b.attribute.width, b.attribute.height, b.attribute.pitch, b.attribute.tiling,
                     (unsigned long long)b.attribute.format, b.attribute.dcc, b.count);
    }
    uint32_t pitch;
    int rgba, tiled = 0, flipping = v.flipped_at && now - v.flipped_at < QUIET_MS * 1000;
    const char *why = judge(&b, &pitch, &rgba, &tiled);
    if (why) tiled = 0;
    if (flipping && why) tell(why);
    int ok = flipping && !why && !v.off;
    atomic_store(&able, ok);
    pthread_mutex_lock(&mutex);
    int visible = shown;
    if (changed) {
        hud_render(&model, picture);
        changed = 0;
    }
    pthread_mutex_unlock(&mutex);
    /* The menu is asked for and cannot be drawn, or is about to be drawn into a tiled buffer
     * for the first time: keep a copy of what is (to be) drawn into, before anything is. */
    if (visible && (tiled ? ok : !ok) && b.registrations && !v.captured) { /* tiled: once it can be drawn */
        v.captured = 1;
        capture(&b);
        if (ok) tell("drawing into tiled buffers (64KB_R_X); a copy of one is in frame.bin");
    }
    int32_t want = ok && visible ? WANT_FLIPS : 0;
    if (want || b.want > 0) (void)game_write(v.pid, v.cave + BOX_AT + offsetof(struct box, want), &want, sizeof want);
    if (!want) return 50000;
    if (b.request != v.done) {
        v.done = b.request;
        int64_t from = now_us();
        int failed = draw(&b);
        if (!game_gone(v.pid))
            (void)kernel_proc_copyin(v.pid, &b.request, (intptr_t)(v.cave + BOX_AT + offsetof(struct box, done)), sizeof b.request);
        if (failed || now_us() - from > WAIT_US) v.slow++;
        else if (v.slow) v.slow--;
        if (v.slow >= SLOW_LIMIT) {
            v.off = 1;
            v.slow = 0;
            tell("drawing fails or is too slow for this game: left to notifications");
        }
    }
    return 100;
}

static void *work(void *unused) {
    (void)unused;
    while (!atomic_load(&stopping)) {
        int sleep = step(config_get().video_hook, now_us());
        usleep((useconds_t)sleep);
    }
    remove_hooks();
    return NULL;
}

void video_start(const char *data_dir) {
    snprintf(folder, sizeof folder, "%s", data_dir);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    running = !pthread_create(&thread, &attr, work, NULL);
    pthread_attr_destroy(&attr);
    if (!running) log_line("screen menu: could not start a thread");
}
void video_stop(void) {
    if (!running) return;
    atomic_store(&stopping, 1);
    pthread_join(thread, NULL);
    running = 0;
}
void video_show(const struct hud *h) {
    pthread_mutex_lock(&mutex);
    shown = h != NULL;
    if (h && memcmp(h, &model, sizeof model)) {
        model = *h;
        changed = 1;
    }
    pthread_mutex_unlock(&mutex);
}
int video_can_draw(void) { return atomic_load(&able); }

/* The console's DASH source (firmware 12.40): while the user records a video clip in the
 * WebM format, SceAvCapture keeps the encoded VP9 pictures and Opus sound in two shared
 * memory rings. They are found through the service's C++ objects and followed with
 * shm_ring.h.
 *
 * Strictly reading: the service's memory is copied with mdbg_copyout; nothing there is
 * opened, mapped, written, attached to or stopped, and no message is sent to it.
 * Everything runs in the caller's thread, from media_next. */
#include "media.h"
#include "app.h"
#include "shm_ring.h"
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#ifndef KERN_PROC_VMMAP
#define KERN_PROC_VMMAP 32
#endif
#define FIRMWARE 0x1240
#define PAGE 0x4000
#define SCAP_VTABLE 0x298e0 /* the ring wrapper object, from the program's base */
#define OBJECT_BYTES 0xe0
#define OBJECT_ID 0xd0
#define MB (1024u * 1024u)
#define SPAN_MAX (64ull * MB)
#define BUFFER_BYTES (8u * MB)
#define QUEUE_BYTES (24u * MB)
#define RINGS 24
#define HOT 6
#define CYCLE_US 3000
#define SEARCH_HOT_US 100000
#define PAGES_SEARCHING 8 /* of the service's heap, each cycle, while rings are missing */
#define PAGES_FOLLOWING 2
#define STALL_US 1500000  /* no picture this long: the recording has stopped */
#define PATIENCE_US 120000 /* one ring waits this long for the other */
#define STEP_US 20000     /* between the last packet before a pause and the first after */

#define VIDEO_META 0x480
#define AUDIO_META 0x10
#define OPUS_DATA_MAX 0x1000 /* the sample ring of the same layout reserves 48 KiB */

enum kind { UNKNOWN, VIDEO, AUDIO, IGNORED };

struct follower {
    struct ring ring;
    int used, failures;
    uint32_t id;
    enum kind kind;
    uint64_t moved_at; /* when a record last came */
};

struct packet {
    struct packet *next;
    int audio, key;
    uint64_t in_us, arrived;
    int width, height;
    size_t length;
    uint8_t data[];
};
struct queue { struct packet *first, *last; };

struct entry { uint64_t start, end; int prot; };

struct media {
    pid_t service;
    uint64_t program;
    struct entry *map;
    size_t map_count, index;
    uint64_t cursor, map_read_at, hot[HOT];
    unsigned hots;
    struct follower rings[RINGS];
    struct follower *video, *audio; /* the ones being sent */
    uint8_t *buffer;
    struct queue pictures, sounds;
    size_t queued;
    struct packet *held;
    /* video continuity */
    int need_key;
    uint32_t frame;
    /* the outgoing timeline */
    int running, sent;
    int64_t offset, last_out;
    uint64_t picture_at, cycled_at, hot_at, checked_at;
    int width, height;
    unsigned long long gaps;
    unsigned backlog[2], backlog_now[2]; /* video, audio */
    uint64_t backlog_at;
    char error[160];
};

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

/* ---------- the service ---------- */
static int peek(void *context, uint64_t address, void *out, size_t n) {
    struct media *m = context;
    uint8_t *p = out;
    while (n) {
        size_t part = PAGE - (size_t)(address % PAGE);
        if (part > n) part = n;
        if (mdbg_copyout(m->service, (intptr_t)address, p, part)) return -1;
        address += part;
        p += part;
        n -= part;
    }
    return 0;
}

static pid_t find_service(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    char *list = NULL;
    pid_t found = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return 0;
    size += size / 3;
    list = malloc(size);
    if (list && !sysctl(mib, 4, list, &size, NULL, 0))
        for (size_t at = 0; !found && at + sizeof(int) <= size;) {
            const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
            if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
            at += (size_t)p->ki_structsize;
            if (strstr(p->ki_comm, "SceAvCapture") || strstr(p->ki_tdname, "SceAvCapture")) found = p->ki_pid;
        }
    free(list);
    return found;
}

static void read_map(struct media *m) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, m->service};
    size_t size = 0;
    m->map_read_at = now_us();
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) { m->map_count = 0; return; }
    size += size / 3;
    char *raw = malloc(size);
    if (!raw || sysctl(mib, 4, raw, &size, NULL, 0)) { free(raw); return; }
    struct entry *fresh = calloc(size / 8 + 1, sizeof *fresh);
    size_t count = 0;
    for (size_t at = 0; fresh && at + sizeof(int) <= size;) {
        struct kinfo_vmentry k;
        int length;
        memcpy(&length, raw + at, sizeof length);
        if (length <= 0 || at + (size_t)length > size) break;
        memset(&k, 0, sizeof k);
        memcpy(&k, raw + at, (size_t)length < sizeof k ? (size_t)length : sizeof k);
        at += (size_t)length;
        fresh[count++] = (struct entry){k.kve_start, k.kve_end, k.kve_protection};
    }
    free(raw);
    if (!fresh) return;
    free(m->map);
    m->map = fresh;
    m->map_count = count;
}

static int readable(const struct media *m, uint64_t from, uint64_t size) {
    uint64_t at = from, end = from + size;
    for (size_t i = 0; i < m->map_count && at < end; i++)
        if (m->map[i].start <= at && at < m->map[i].end) {
            if (!(m->map[i].prot & 1)) return 0;
            at = m->map[i].end;
        }
    return at >= end;
}

/* ---------- finding rings ---------- */
static void forget_ring(struct media *m, struct follower *f) {
    if (m->video == f) m->video = NULL;
    if (m->audio == f) m->audio = NULL;
    f->used = 0;
}

static void consider(struct media *m, uint64_t at) {
    uint8_t o[OBJECT_BYTES];
    if (peek(m, at, o, sizeof o)) return;
    uint64_t address = u64(o + 8), size = u64(o + 0x10);
    int32_t descriptor = (int32_t)u32(o + 0x18);
    uint32_t id = u32(o + OBJECT_ID);
    if (descriptor < 0 || !address || address == UINT64_MAX || address % PAGE || size < PAGE || size > SPAN_MAX) return;
    if (!readable(m, address, size)) {
        if (now_us() - m->map_read_at < 200000) return;
        read_map(m);
        if (!readable(m, address, size)) return;
    }
    uint32_t header[4];
    if (peek(m, address, header, sizeof header) || header[0] != size) return;
    struct follower *slot = NULL;
    for (int i = 0; i < RINGS; i++) {
        struct follower *f = &m->rings[i];
        if (f->used && f->ring.address == address) {
            if (f->id == id && f->ring.size == size) return;
            forget_ring(m, f); /* the address now holds another ring */
        }
        if (!f->used && !slot) slot = f;
    }
    if (!slot) return;
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->id = id;
    slot->ring.address = address;
    slot->ring.size = size;
}

static void search_page(struct media *m, uint64_t address) {
    static uint64_t words[PAGE / 8]; /* one source exists at a time */
    if (peek(m, address, words, PAGE)) return;
    for (size_t w = 0; w < PAGE / 8; w++) {
        if (words[w] != m->program + SCAP_VTABLE) continue;
        unsigned i = 0;
        while (i < HOT && m->hot[i] != address) i++;
        if (i == HOT) m->hot[m->hots++ % HOT] = address;
        consider(m, address + w * 8);
    }
}

/* Pages that have held ring objects, and their neighbours, are searched often. */
static void search_hot(struct media *m) {
    for (unsigned i = 0; i < HOT; i++) {
        if (!m->hot[i]) continue;
        for (int near = -2; near <= 2; near++) {
            uint64_t a = m->hot[i] + (uint64_t)(int64_t)near * PAGE;
            if (readable(m, a, PAGE)) search_page(m, a);
        }
    }
}

/* Goes on through the service's writable memory. Returns 1 when a pass is complete. */
static int search_step(struct media *m, unsigned pages) {
    while (pages) {
        if (m->index >= m->map_count) {
            m->index = 0;
            m->cursor = 0;
            read_map(m);
            return 1;
        }
        const struct entry e = m->map[m->index];
        if ((e.prot & 3) != 3 || e.end - e.start > SPAN_MAX) { m->index++; m->cursor = 0; continue; }
        if (m->cursor < e.start || m->cursor >= e.end) m->cursor = e.start;
        search_page(m, m->cursor);
        pages--;
        m->cursor += PAGE;
        if (m->cursor >= e.end) { m->index++; m->cursor = 0; }
    }
    return 0;
}

/* What the rings hold already is old, a finished recording perhaps: follow from their ends. */
static void skip_present(struct media *m) {
    for (int i = 0; i < RINGS; i++) {
        struct follower *f = &m->rings[i];
        struct ring_state s;
        if (!f->used) continue;
        f->ring.attached = !ring_state(&f->ring, peek, m, &s);
        if (f->ring.attached) f->ring.at = s.produced;
    }
}

static int attach(struct media *m) {
    m->service = find_service();
    if (!m->service) { snprintf(m->error, sizeof m->error, "SceAvCapture is not running"); return -1; }
    m->program = (uint64_t)kernel_dynlib_mapbase_addr(m->service, 0);
    if (!m->program) { snprintf(m->error, sizeof m->error, "cannot locate SceAvCapture in memory"); return -1; }
    memset(m->rings, 0, sizeof m->rings);
    memset(m->hot, 0, sizeof m->hot);
    m->video = m->audio = NULL;
    m->index = 0;
    m->cursor = 0;
    read_map(m);
    if (!m->map_count) { snprintf(m->error, sizeof m->error, "cannot read SceAvCapture's memory map"); return -1; }
    /* Whatever exists now is found at once; a recording may already be running. */
    while (!search_step(m, 64)) {}
    skip_present(m);
    return 0;
}

/* ---------- queues ---------- */
static void drop_first(struct media *m, struct queue *q) {
    struct packet *p = q->first;
    q->first = p->next;
    if (!q->first) q->last = NULL;
    m->queued -= p->length;
    free(p);
}
static void clear(struct media *m, struct queue *q) {
    while (q->first) drop_first(m, q);
}

static void push(struct media *m, int audio, int key, uint64_t pts, const uint8_t *data, size_t length, int width,
                 int height) {
    struct queue *q = audio ? &m->sounds : &m->pictures;
    struct packet *p = m->queued + length <= QUEUE_BYTES ? malloc(sizeof *p + length) : NULL;
    if (!p) { /* the reader is far behind: start over */
        clear(m, &m->pictures);
        clear(m, &m->sounds);
        m->need_key = 1;
        m->running = 0;
        m->gaps++;
        return;
    }
    *p = (struct packet){NULL, audio, key, pts * 25 / 6 /* ticks of 240 kHz */, now_us(), width, height, length};
    memcpy(p->data, data, length);
    if (q->last) q->last->next = p; else q->first = p;
    q->last = p;
    m->queued += length;
}

/* ---------- records ---------- */
static int vp9_key(const uint8_t *d, size_t n) {
    return n > 4 && !(d[0] & 0x0C) && !memcmp(d + 1, "\x49\x83\x42", 3);
}

struct delivery { struct media *m; struct follower *f; };

static void record(void *user, const uint8_t *bytes, size_t length) {
    struct delivery *delivery = user;
    struct media *m = delivery->m;
    struct follower *f = delivery->f;
    uint32_t meta_size = u32(bytes), data_max = u32(bytes + 4), size = u32(bytes + 8);
    const uint8_t *meta = bytes + 16, *data = meta + meta_size;
    (void)length;
    if (!size) return;
    if (f->kind == UNKNOWN) {
        if (meta_size == VIDEO_META && (data[0] & 0xC0) == 0x80) f->kind = VIDEO; /* a VP9 frame marker */
        else if (meta_size == AUDIO_META && data_max <= OPUS_DATA_MAX) f->kind = AUDIO;
        else f->kind = IGNORED; /* the always present HEVC and sample rings among them */
        if (f->kind != IGNORED) log_line("capture: %s ring found (%06x)", f->kind == VIDEO ? "VP9" : "Opus", f->id);
    }
    if (f->kind == IGNORED) return;
    uint64_t now = now_us();
    f->moved_at = now;
    /* A newer ring takes over once the one in use has fallen silent. */
    struct follower **chosen = f->kind == VIDEO ? &m->video : &m->audio;
    if (*chosen != f) {
        if (*chosen && now - (*chosen)->moved_at < 500000) return;
        *chosen = f;
        if (f->kind == VIDEO) m->need_key = 1;
    }
    if (f->kind == AUDIO) {
        push(m, 1, 1, u64(meta + 8), data, size, 0, 0);
        return;
    }
    uint32_t frame = u32(meta + 0x30), width = u32(meta + 0x4c), height = u32(meta + 0x50);
    if (width < 16 || width > 8192 || height < 16 || height > 8192 || (data[0] & 0xC0) != 0x80) return;
    if (!m->need_key && frame != m->frame + 1) {
        m->need_key = 1;
        m->gaps++;
    }
    m->frame = frame;
    int key = vp9_key(data, size);
    if (m->need_key && !key) return;
    m->need_key = 0;
    push(m, 0, key, u64(meta + 0x18), data, size, (int)width, (int)height);
}

static void cycle(struct media *m) {
    for (int i = 0; i < RINGS; i++) {
        struct follower *f = &m->rings[i];
        if (!f->used || f->kind == IGNORED) continue;
        struct delivery delivery = {m, f};
        if ((f == m->video || f == m->audio) && f->ring.attached) {
            struct ring_state s;
            if (!ring_state(&f->ring, peek, m, &s) && s.produced >= f->ring.at) {
                unsigned percent = (unsigned)((s.produced - f->ring.at) * 100 / (f->ring.size - RING_HEADER));
                unsigned *most = &m->backlog_now[f == m->audio];
                if (percent > *most) *most = percent > 100 ? 100 : percent;
            }
        }
        if (ring_poll(&f->ring, peek, m, m->buffer, BUFFER_BYTES, record, &delivery) < 0) {
            if (++f->failures > 100) forget_ring(m, f);
        } else f->failures = 0;
    }
    uint64_t now = now_us(); /* after the polls, which stamp the rings */
    if (now - m->backlog_at >= 2000000) {
        memcpy(m->backlog, m->backlog_now, sizeof m->backlog);
        memset(m->backlog_now, 0, sizeof m->backlog_now);
        m->backlog_at = now;
    }
    if (now - m->hot_at >= SEARCH_HOT_US) {
        search_hot(m);
        m->hot_at = now;
    }
    int following = m->video && m->audio && now - m->video->moved_at < STALL_US;
    search_step(m, following ? PAGES_FOLLOWING : PAGES_SEARCHING);
    /* The service can restart, after rest mode for one. */
    if (!following && now - m->checked_at >= 5000000) {
        m->checked_at = now;
        pid_t current = find_service();
        if (current && current != m->service && attach(m)) log_line("capture: %s", m->error);
    }
}

/* ---------- the outgoing timeline ---------- */
/* Takes the next packet that may go out, NULL when it is not yet its turn. */
static struct packet *next(struct media *m, uint64_t now) {
    if (m->running && now - m->picture_at > STALL_US && !m->pictures.first) {
        m->running = 0; /* the recording stopped; what comes next starts with a key frame */
        m->need_key = 1;
    }
    if (!m->running) {
        struct packet *v = m->pictures.first;
        while (m->sounds.first && now - m->sounds.first->arrived > 500000) drop_first(m, &m->sounds);
        if (!v) return NULL;
        if (!v->key) { drop_first(m, &m->pictures); return NULL; }
        m->offset = (int64_t)v->in_us - (m->sent ? m->last_out + STEP_US : 0);
        while (m->sounds.first && m->sounds.first->in_us < v->in_us) drop_first(m, &m->sounds);
        m->running = 1;
        m->picture_at = now;
    }
    struct packet *v = m->pictures.first, *a = m->sounds.first;
    struct queue *q;
    if (v && a) q = a->in_us < v->in_us ? &m->sounds : &m->pictures;
    else if (v && now - v->arrived >= PATIENCE_US) q = &m->pictures;
    else if (a && now - a->arrived >= PATIENCE_US) q = &m->sounds;
    else return NULL;
    struct packet *p = q->first;
    q->first = p->next;
    if (!q->first) q->last = NULL;
    m->queued -= p->length;
    int64_t out = (int64_t)p->in_us - m->offset;
    if (m->sent && (out > m->last_out + 1000000 || out < m->last_out - 1000000)) {
        /* The clock jumped: sound is discarded, pictures wait for a key frame. */
        if (!p->audio) {
            m->running = 0;
            if (!p->key) { m->need_key = 1; clear(m, &m->pictures); }
            else { m->offset = (int64_t)p->in_us - (m->last_out + STEP_US); m->running = 1; out = m->last_out + STEP_US; }
        }
        if (p->audio || !m->running) { free(p); return NULL; }
    }
    if (out < 0) { free(p); return NULL; }
    if (!p->audio) {
        m->picture_at = now;
        m->width = p->width;
        m->height = p->height;
    }
    if (out > m->last_out) m->last_out = out;
    m->sent = 1;
    p->in_us = (uint64_t)out;
    return p;
}

int media_next(struct media *m, struct media_packet *out) {
    free(m->held);
    m->held = NULL;
    uint64_t began = now_us();
    if (began - m->cycled_at >= CYCLE_US) {
        m->cycled_at = began;
        cycle(m);
    }
    /* Read after the cycle: no packet or ring may seem to come from the future. */
    uint64_t now = now_us();
    struct packet *p = next(m, now);
    if (!p) {
        usleep(CYCLE_US);
        return 0;
    }
    m->held = p;
    *out = (struct media_packet){p->audio, p->key, (int64_t)p->in_us, p->data, p->length};
    return 1;
}

void media_restart(struct media *m) {
    clear(m, &m->pictures);
    clear(m, &m->sounds);
    skip_present(m);
    m->need_key = 1;
    m->running = 0;
    m->sent = 0;
    m->last_out = 0;
}

void media_status(const struct media *m, struct media_status *out) {
    uint64_t now = now_us();
    *out = (struct media_status){m->video && now - m->video->moved_at < STALL_US,
                                 m->audio && now - m->audio->moved_at < STALL_US, m->width, m->height, m->gaps,
                                 m->backlog[0], m->backlog[1]};
}
const char *media_error(const struct media *m) { return m->error; }
const char *media_name(void) { return "capture"; }

struct media *media_open(char *error, size_t max) {
    uint32_t firmware = kernel_get_fw_version();
    /* The layouts were measured on 12.40. Nothing here writes to the service, so another
     * firmware is tried: rings are recognised by their contents, not by the version. */
    if ((firmware >> 16) != FIRMWARE)
        log_line("capture: firmware %x.%02x, layouts were measured on 12.40; trying anyway", firmware >> 24,
                 (firmware >> 16) & 0xff);
    struct media *m = calloc(1, sizeof *m);
    if (m) m->buffer = malloc(BUFFER_BYTES);
    if (!m || !m->buffer) {
        snprintf(error, max, "out of memory");
        media_close(m);
        return NULL;
    }
    m->need_key = 1;
    if (attach(m)) {
        snprintf(error, max, "%s", m->error);
        media_close(m);
        return NULL;
    }
    log_line("capture: reading SceAvCapture (pid %d)", (int)m->service);
    return m;
}

void media_close(struct media *m) {
    if (!m) return;
    clear(m, &m->pictures);
    clear(m, &m->sounds);
    free(m->held);
    free(m->map);
    free(m->buffer);
    free(m);
}

/* Watches SceAvCapture's shm_scap rings for a while, strictly reading: what arrives, when
 * key frames come, what the sound looks like, and whether the rings keep filling after the
 * manual recording is stopped.
 *
 * Memory of the service is read with mdbg_copyout only: nothing there is opened, mapped,
 * written, attached to or stopped, and no IPMI message or event flag is touched. Rings are
 * found through the service's C++ objects by vtable address (firmware 12.40 only).
 *
 * Output goes to /data/ps5-stream/watch/ and watch_report.txt, bounded in size. A separate
 * thread does the disk writes so a slow disk does not make the reader miss records. The
 * output holds game picture and sound: keep it private. */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include "../src/shm_ring.h"

#ifndef KERN_PROC_VMMAP
#define KERN_PROC_VMMAP 32
#endif
#ifndef BASE_DIR
#define BASE_DIR "/data/ps5-stream"
#endif
#define FOLDER BASE_DIR "/watch"
#define REPORT BASE_DIR "/watch_report.txt"
#define FIRMWARE 0x1240
#define PAGE 0x4000

#ifndef DURATION_US
#define DURATION_US 90000000ULL
#define STOP_MARK_US 60000000ULL /* when the user is asked to stop the recording */
#endif
#define POLL_US 4000
#define MB (1024ULL * 1024)
#define VIDEO_CAP (110 * MB)
#define AUDIO_CAP (34 * MB)
#define OTHER_CAP (4 * MB)
#define FREE_FLOOR (2048 * MB) /* nothing is saved with less free space than this */
#define QUEUE_CAP (48 * MB)
#define AUDIO_FULL_US 8000000ULL /* sound is saved whole this long, then two records a second */

#define RINGS 24
#define OBJECT_BYTES 0xe0
#define SPAN_MAX (64 * MB)
#define BUFFER_BYTES (8 * MB)
#define CHANNELS 12

/* ---------- writer thread ---------- */
struct item { struct item *next; int fd, sync; size_t length; unsigned char data[]; };
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static struct item *first, *last;
static size_t queued;
static int finishing, threaded, report = -1;
static unsigned long long dropped_writes, write_errors;

static void *writer(void *unused) {
    (void)unused;
    pthread_mutex_lock(&mutex);
    for (;;) {
        while (!first && !finishing) pthread_cond_wait(&wake, &mutex);
        struct item *i = first;
        if (!i) break;
        first = i->next;
        if (!first) last = NULL;
        pthread_mutex_unlock(&mutex);
        int ok = write(i->fd, i->data, i->length) == (ssize_t)i->length;
        if (i->sync) fsync(i->fd);
        pthread_mutex_lock(&mutex);
        queued -= i->length;
        if (!ok) write_errors++;
        free(i);
    }
    pthread_mutex_unlock(&mutex);
    return NULL;
}

static void submit(int fd, int sync, const void *head, size_t head_length, const void *data, size_t length) {
    if (fd < 0) return;
    if (!threaded) {
        if (head_length) (void)!write(fd, head, head_length);
        (void)!write(fd, data, length);
        if (sync) fsync(fd);
        return;
    }
    size_t total = head_length + length;
    pthread_mutex_lock(&mutex);
    struct item *i = queued + total <= QUEUE_CAP ? malloc(sizeof *i + total) : NULL;
    if (!i) dropped_writes++;
    else {
        i->next = NULL;
        i->fd = fd;
        i->sync = sync;
        i->length = total;
        if (head_length) memcpy(i->data, head, head_length);
        memcpy(i->data + head_length, data, length);
        if (last) last->next = i; else first = i;
        last = i;
        queued += total;
        pthread_cond_signal(&wake);
    }
    pthread_mutex_unlock(&mutex);
}

static unsigned long long started;
static unsigned long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000ULL + (unsigned long long)t.tv_nsec / 1000;
}
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    char line[900];
    unsigned long long t = now_us() - started;
    int head = snprintf(line, sizeof line, "[%3llu.%03llu] ", t / 1000000, t / 1000 % 1000);
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line + head, sizeof line - (size_t)head - 1, format, ap);
    va_end(ap);
    if (n < 0) return;
    n += head;
    if ((size_t)n > sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    submit(report, 1, NULL, 0, line, (size_t)n);
}
static void notify(const char *text) {
    struct { char reserved[45]; char message[3075]; } request;
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    memset(&request, 0, sizeof request);
    snprintf(request.message, sizeof request.message, "%s", text);
    sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
}

/* ---------- the service's memory ---------- */
static pid_t service;
static uint64_t program;

static int peek(void *unused, uint64_t address, void *out, size_t n) {
    (void)unused;
    unsigned char *p = out;
    while (n) {
        size_t part = PAGE - (size_t)(address % PAGE);
        if (part > n) part = n;
        if (mdbg_copyout(service, (intptr_t)address, p, part)) return -1;
        address += part;
        p += part;
        n -= part;
    }
    return 0;
}

struct entry { uint64_t start, end; int prot; };
static struct entry *map;
static size_t map_count;
static unsigned long long map_read_at;

static void read_map(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, service};
    size_t size = 0;
    map_read_at = now_us();
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return;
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
    free(map);
    map = fresh;
    map_count = count;
}
static int readable(uint64_t from, uint64_t size) {
    uint64_t at = from, end = from + size;
    for (size_t i = 0; i < map_count && at < end; i++)
        if (map[i].start <= at && at < map[i].end) {
            if (!(map[i].prot & 1)) return 0;
            at = map[i].end;
        }
    return at >= end;
}

/* ---------- rings ---------- */
enum kind { UNKNOWN, VIDEO, AUDIO, OTHER };
static const char *const KIND_NAMES[] = {"unknown", "video", "audio", "other"};

struct watched {
    struct ring ring;
    int used, fd, serial, failures;
    uint32_t id;
    enum kind kind;
    unsigned long long saved, found_at, first_sound, last_save_second;
    unsigned saved_this_second;
    /* per second */
    unsigned long long second_records, second_bytes, second_sound;
    /* video */
    uint32_t width, height, frame;
    uint64_t pts, step, key_pts;
    uint32_t key_frame;
    unsigned keys, step_changes;
    /* sound */
    float peak[CHANNELS];
    unsigned long long implausible, samples, sound_records;
    int peak16, sample_logged;
};
static struct watched rings[RINGS];
static int serials;
static unsigned long long saved_total[4];
static int saving = 1;
#define FILES 256
static int opened[FILES], opened_count;

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void keep(struct watched *w, const uint8_t *record, size_t length, int always) {
    static const unsigned long long caps[4] = {OTHER_CAP, VIDEO_CAP, AUDIO_CAP, OTHER_CAP};
    if (!saving || (!always && saved_total[w->kind] + length > caps[w->kind])) return;
    if (w->fd < 0) {
        char path[200];
        snprintf(path, sizeof path, FOLDER "/%02d_%s_%06x.rec", w->serial, KIND_NAMES[w->kind], w->id);
        w->fd = opened_count < FILES ? open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600) : -1;
        if (w->fd < 0) { say("cannot create %s", path); return; }
        opened[opened_count++] = w->fd;
        say("ring %d saves to %s", w->serial, path);
    }
    struct { char magic[4]; uint32_t length; uint64_t time; } head = {{'S', 'R', 'E', 'C'}, (uint32_t)length,
                                                                        now_us() - started};
    submit(w->fd, 0, &head, sizeof head, record, length);
    w->saved += length;
    saved_total[w->kind] += length;
}

static void video_record(struct watched *w, const uint8_t *record, size_t length) {
    uint32_t meta_size = u32(record), data_size = u32(record + 8);
    const uint8_t *meta = record + 16, *data = meta + meta_size;
    uint64_t pts = u64(meta + 0x18);
    uint32_t frame = u32(meta + 0x30), width = u32(meta + 0x4c), height = u32(meta + 0x50);
    if (width != w->width || height != w->height) {
        say("ring %d RESOLUTION %ux%u -> %ux%u at frame %u", w->serial, w->width, w->height, width, height, frame);
        w->width = width;
        w->height = height;
    }
    if (w->pts) {
        uint64_t step = pts - w->pts;
        if (step != w->step && w->step_changes++ < 200)
            say("ring %d pts step %llu -> %llu (%.2f fps) at frame %u, frame counter +%u", w->serial,
                (unsigned long long)w->step, (unsigned long long)step, step ? 240000.0 / (double)step : 0, frame,
                frame - w->frame);
        w->step = step;
    }
    w->pts = pts;
    w->frame = frame;

    int hevc = 0, h264 = 0, key = 0, parameters = 0;
    char list[160];
    size_t listed = 0;
    list[0] = 0;
    for (size_t i = 0; i + 4 < data_size; i++) {
        if (data[i] || data[i + 1] || data[i + 2] != 1) continue;
        uint8_t b = data[i + 3];
        int type;
        if (!(b & 0x81) && data[i + 4] == 1) {
            hevc = 1;
            type = b >> 1 & 63;
            key |= type >= 16 && type <= 23;
            parameters |= type >= 32 && type <= 34;
        } else {
            h264 = 1;
            type = b & 31;
            key |= type == 5;
            parameters |= type == 7 || type == 8;
        }
        if (listed + 8 < sizeof list) listed += (size_t)snprintf(list + listed, sizeof list - listed, "%d ", type);
        i += 3;
    }
    if (key || parameters) {
        say("ring %d KEY%s%s: %s frame %u pts %llu bytes %u NAL types %s; since previous key %d frames %.3f s",
            w->serial, key ? " IDR/IRAP" : "", parameters ? " PARAMETERS" : "",
            hevc ? "HEVC" : h264 ? "H.264?" : "unrecognised", frame, (unsigned long long)pts, data_size, list,
            w->keys ? (int)(frame - w->key_frame) : -1, w->keys ? (double)(pts - w->key_pts) / 240000.0 : -1.0);
        if (key) {
            w->keys++;
            w->key_frame = frame;
            w->key_pts = pts;
        }
    }
    /* Key frames are kept even past the cap: they are few and what the run is for. */
    keep(w, record, length, key || parameters);
}

static void sound_record(struct watched *w, const uint8_t *record, size_t length) {
    uint32_t meta_size = u32(record), data_size = u32(record + 8);
    const uint8_t *meta = record + 16, *data = meta + meta_size;
    if (w->kind == AUDIO && meta_size >= 16) {
        uint64_t pts = u64(meta + 8);
        if (w->pts && pts - w->pts != w->step) {
            if (w->step_changes++ < 100)
                say("ring %d sound pts step %llu -> %llu", w->serial, (unsigned long long)w->step,
                    (unsigned long long)(pts - w->pts));
            w->step = pts - w->pts;
        }
        w->pts = pts;
    }
    size_t i = 0;
    while (i < data_size && !data[i]) i++;
    if (i == data_size) return; /* all zero */
    w->second_sound++;
    w->sound_records++;
    /* Two readings of the same bytes, to tell float from integer samples later. */
    for (size_t s = 0; s < data_size / 4; s++) {
        float v;
        memcpy(&v, data + 4 * s, 4);
        w->samples++;
        if (!(fabsf(v) <= 8.0f)) w->implausible++; /* NaN fails too */
        else if (fabsf(v) > w->peak[s % CHANNELS]) w->peak[s % CHANNELS] = fabsf(v);
    }
    for (size_t s = 0; s < data_size / 2; s++) {
        int16_t v;
        memcpy(&v, data + 2 * s, 2);
        int a = v < 0 ? -(int)v : v;
        if (a > w->peak16) w->peak16 = a;
    }
    if (!w->sample_logged) {
        w->sample_logged = 1;
        say("ring %d FIRST SOUND: data %u bytes, first non-zero byte at %zu", w->serial, data_size, i);
        size_t from = i & ~(size_t)15;
        for (int line = 0; line < 4 && from + 16 <= data_size; line++, from += 16) {
            char hex[40];
            for (int j = 0; j < 16; j++) snprintf(hex + 2 * j, 3, "%02x", data[from + (size_t)j]);
            say("ring %d  +%05zx %s", w->serial, from, hex);
        }
    }
    unsigned long long t = now_us() - started, second = t / 1000000;
    if (!w->first_sound) w->first_sound = t;
    if (second != w->last_save_second) {
        w->last_save_second = second;
        w->saved_this_second = 0;
    }
    if (t - w->first_sound < AUDIO_FULL_US || w->saved_this_second < 2) {
        keep(w, record, length, 0);
        w->saved_this_second++;
    }
}

static void record(void *user, const uint8_t *bytes, size_t length) {
    struct watched *w = user;
    uint32_t meta_size = u32(bytes), data_size = u32(bytes + 8);
    if (w->kind == UNKNOWN) {
        w->kind = meta_size == 0x480 ? VIDEO : meta_size == 0x10 ? AUDIO : OTHER;
        say("ring %d is %s: meta 0x%x data_max 0x%x first data %u bytes", w->serial, KIND_NAMES[w->kind], meta_size,
            u32(bytes + 4), data_size);
    }
    w->second_records++;
    w->second_bytes += data_size;
    if (w->kind == VIDEO && meta_size >= 0x64) video_record(w, bytes, length);
    else sound_record(w, bytes, length);
}

static void drop(struct watched *w, const char *why) {
    say("ring %d closed (%s): %llu records, lost %llu, bad %llu, restarts %llu, keys %u, saved %llu bytes",
        w->serial, why, w->ring.records, w->ring.lost, w->ring.bad, w->ring.restarts, w->keys, w->saved);
    w->used = 0; /* its file is closed at the end, after the writer has drained */
}

/* ---------- finding rings ---------- */
static const struct kind_of_object { uint32_t vtable, id_at; int ring; const char *name; } OBJECTS[] = {
    {0x298e0, 0xd0, 1, "scap"}, {0x29900, 0x88, 0, "image"}, {0x29940, 0x90, 0, "ucap"},
};

static void consider(const struct kind_of_object *k, uint64_t at) {
    unsigned char o[OBJECT_BYTES];
    if (peek(NULL, at, o, sizeof o)) return;
    uint64_t address = u64(o + 8), size = u64(o + 0x10);
    int32_t descriptor = (int32_t)u32(o + 0x18);
    uint32_t id = u32(o + k->id_at);
    if (descriptor < 0 || !address || address == UINT64_MAX || address % PAGE || size < PAGE || size > SPAN_MAX) return;
    if (!readable(address, size)) {
        if (now_us() - map_read_at < 200000) return;
        read_map();
        if (!readable(address, size)) return;
    }
    if (!k->ring) {
        static uint64_t seen[32];
        static unsigned count;
        for (unsigned i = 0; i < 32; i++)
            if (seen[i] == (address ^ id)) return;
        seen[count++ % 32] = address ^ id;
        say("object %s_%06x address 0x%llx size 0x%llx", k->name, id, (unsigned long long)address,
            (unsigned long long)size);
        return;
    }
    uint32_t header[4];
    if (peek(NULL, address, header, sizeof header) || header[0] != size) return;
    struct watched *slot = NULL;
    for (int i = 0; i < RINGS; i++) {
        struct watched *w = &rings[i];
        if (w->used && w->ring.address == address) {
            if (w->id == id && w->ring.size == size) return;
            drop(w, "address reused");
        }
        if (!w->used && !slot) slot = w;
    }
    if (!slot) return;
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->fd = -1;
    slot->serial = ++serials;
    slot->id = id;
    slot->ring.address = address;
    slot->ring.size = size;
    slot->found_at = now_us();
    say("ring %d NEW scap_%06x address 0x%llx size 0x%llx write 0x%x reserve_end 0x%x wraps %u", slot->serial, id,
        (unsigned long long)address, (unsigned long long)size, header[1], header[2], header[3]);
}

/* Pages that have held ring objects are searched often, everything else in the background. */
#define HOT 6
static uint64_t hot_pages[HOT];
static unsigned hot_count;
static void remember(uint64_t page_address) {
    for (unsigned i = 0; i < HOT; i++)
        if (hot_pages[i] == page_address) return;
    hot_pages[hot_count++ % HOT] = page_address;
}

static void search_page(uint64_t address) {
    static uint64_t words[PAGE / 8];
    if (peek(NULL, address, words, PAGE)) return;
    for (size_t w = 0; w < PAGE / 8; w++)
        for (size_t k = 0; k < sizeof OBJECTS / sizeof *OBJECTS; k++)
            if (words[w] == program + OBJECTS[k].vtable) {
                remember(address);
                consider(&OBJECTS[k], address + w * 8);
            }
}

static unsigned long long cycles;
static void search_step(unsigned pages) {
    static size_t index;
    static uint64_t cursor;
    while (pages) {
        if (index >= map_count) {
            index = 0;
            cursor = 0;
            cycles++;
            read_map();
            return;
        }
        const struct entry e = map[index];
        if ((e.prot & 3) != 3 || e.end - e.start > SPAN_MAX) { index++; cursor = 0; continue; }
        if (cursor < e.start || cursor >= e.end) cursor = e.start;
        search_page(cursor);
        pages--;
        cursor += PAGE;
        if (cursor >= e.end) { index++; cursor = 0; }
    }
}
static void search_hot(void) {
    for (unsigned i = 0; i < HOT; i++) {
        if (!hot_pages[i]) continue;
        /* New objects tend to sit near earlier ones: the neighbours are searched too. */
        for (int near = -2; near <= 2; near++) {
            uint64_t a = hot_pages[i] + (uint64_t)(int64_t)near * PAGE;
            if (readable(a, PAGE)) search_page(a);
        }
    }
}

/* ---------- telemetry ---------- */
static unsigned long long free_bytes(void) {
    struct statvfs v;
    if (statvfs(BASE_DIR, &v)) return 0;
    return (unsigned long long)v.f_bavail * v.f_frsize;
}

static void telemetry(void) {
    for (int i = 0; i < RINGS; i++) {
        struct watched *w = &rings[i];
        if (!w->used) continue;
        if (w->kind == VIDEO)
            say("ring %d video: %llu frames %llu kbit %ux%u write 0x%x wraps %u keys %u lost %llu bad %llu", w->serial,
                w->second_records, w->second_bytes * 8 / 1000, w->width, w->height, w->ring.write, w->ring.wraps,
                w->keys, w->ring.lost, w->ring.bad);
        else
            say("ring %d %s: %llu records, %llu with sound, write 0x%x wraps %u lost %llu bad %llu", w->serial,
                KIND_NAMES[w->kind], w->second_records, w->second_sound, w->ring.write, w->ring.wraps, w->ring.lost,
                w->ring.bad);
        if (w->kind != VIDEO && w->second_sound) {
            char peaks[200];
            size_t n = 0;
            for (int c = 0; c < CHANNELS; c++) n += (size_t)snprintf(peaks + n, sizeof peaks - n, "%.4f ", w->peak[c]);
            say("ring %d as float32x12 peaks %s implausible %llu of %llu; as int16 peak %d", w->serial, peaks,
                w->implausible, w->samples, w->peak16);
            memset(w->peak, 0, sizeof w->peak);
            w->implausible = w->samples = 0;
            w->peak16 = 0;
        }
        w->second_records = w->second_bytes = w->second_sound = 0;
    }
}

int main(void) {
    started = now_us();
    mkdir(BASE_DIR, 0700);
    mkdir(FOLDER, 0700);
    report = open(REPORT, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (report < 0) { notify("SHM watch: cannot write " REPORT); return 1; }
    uint32_t firmware = kernel_get_fw_version();
    say("shm watch, firmware 0x%08x", firmware);
    if ((firmware >> 16) != FIRMWARE) {
        say("unknown firmware: nothing is read");
        notify("SHM watch: firmware is not 12.40, stopped");
        return 1;
    }
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    char *list = NULL;
    if (!sysctl(mib, 4, NULL, &size, NULL, 0) && size) {
        size += size / 3;
        list = malloc(size);
        if (list && sysctl(mib, 4, list, &size, NULL, 0)) size = 0;
    }
    for (size_t at = 0; list && at + sizeof(int) <= size;) {
        const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
        if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
        at += (size_t)p->ki_structsize;
        if (strstr(p->ki_comm, "SceAvCapture") || strstr(p->ki_tdname, "SceAvCapture")) { service = p->ki_pid; break; }
    }
    free(list);
    if (!service) { say("SceAvCapture not found"); notify("SHM watch: SceAvCapture not found"); return 1; }
    program = (uint64_t)kernel_dynlib_mapbase_addr(service, 0);
    say("SceAvCapture pid %d program base 0x%llx", (int)service, (unsigned long long)program);
    uint8_t *buffer = malloc(BUFFER_BYTES);
    if (!program || !buffer) { say("cannot start"); notify("SHM watch: cannot start"); return 1; }
    unsigned long long space = free_bytes();
    saving = space >= FREE_FLOOR;
    say("free space %llu MB%s", space / MB, saving ? "" : ": too little, telemetry only");

    pthread_t thread;
    threaded = !pthread_create(&thread, NULL, writer, NULL);
    say("writer thread %s", threaded ? "running" : "not available, writing directly");
    read_map();
    /* Everything present now is found before the user is asked to start recording. */
    unsigned long long before = cycles;
    while (cycles == before && map_count) search_step(64);
    say("first search done");
    notify("SHM watch started\nStart a NEW recording now (90 s)");
    started = now_us();
    say("watch begins");

    unsigned long long next_second = 1000000, next_hot = 0, next_space = 5000000;
    int stop_marked = 0;
    for (;;) {
        unsigned long long t = now_us() - started;
        if (t >= DURATION_US) break;
        for (int i = 0; i < RINGS; i++) {
            struct watched *w = &rings[i];
            if (!w->used) continue;
            unsigned long long restarts = w->ring.restarts;
            if (ring_poll(&w->ring, peek, NULL, buffer, BUFFER_BYTES, record, w) < 0) {
                if (++w->failures > 100) drop(w, "no longer readable");
            } else w->failures = 0;
            if (w->ring.restarts != restarts) {
                say("ring %d restarted from the beginning", w->serial);
                w->pts = 0;
            }
        }
        if (t >= next_hot) {
            search_hot();
            next_hot = t + 100000;
        }
        search_step(8);
        if (t >= next_second) {
            telemetry();
            next_second += 1000000;
        }
        if (t >= next_space) {
            if (saving && free_bytes() < FREE_FLOOR) {
                saving = 0;
                say("free space below the floor: saving stopped");
            }
            next_space += 5000000;
        }
        if (!stop_marked && t >= STOP_MARK_US) {
            stop_marked = 1;
            say("MARK: user asked to stop the recording");
            notify("SHM watch: STOP the recording now\nKeep the game running (30 s)");
        }
        usleep(POLL_US);
    }
    for (int i = 0; i < RINGS; i++)
        if (rings[i].used) drop(&rings[i], "end of watch");
    pthread_mutex_lock(&mutex);
    unsigned long long drops = dropped_writes, errors = write_errors;
    pthread_mutex_unlock(&mutex);
    say("finished: %d rings seen, video %llu bytes, sound %llu bytes, other %llu bytes, search cycles %llu, "
        "writes dropped %llu failed %llu",
        serials, saved_total[VIDEO], saved_total[AUDIO], saved_total[OTHER], cycles, drops, errors);
    if (threaded) {
        pthread_mutex_lock(&mutex);
        finishing = 1;
        pthread_cond_signal(&wake);
        pthread_mutex_unlock(&mutex);
        pthread_join(thread, NULL);
        threaded = 0;
    }
    for (int i = 0; i < opened_count; i++) {
        fsync(opened[i]);
        close(opened[i]);
    }
    fsync(report);
    close(report);
    notify("SHM watch finished\n" FOLDER "/");
    return 0;
}

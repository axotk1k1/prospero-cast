/* Runs src/source_capture.c on the host against a pretend capture service: the always
 * present HEVC and sample rings, a left over recording that must not be sent, and two
 * recordings made while the source is open, with a pause between them. */
#include "../src/source_capture.c"
#include <stdarg.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sys/mman.h>

void log_line(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vprintf(format, ap);
    va_end(ap);
    putchar('\n');
}

#define BASE 0x40000000ULL /* pretend program base */
#define ARENA (16 * 1024 * 1024)
static _Alignas(PAGE) unsigned char arena[ARENA];
#define MIB (1024 * 1024)
#define HEAP 0

uint32_t kernel_get_fw_version(void) { return 0x12400009; }
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle) { (void)pid; (void)handle; return (intptr_t)BASE; }
int mdbg_copyout(pid_t pid, intptr_t address, void *out, size_t n) {
    (void)pid;
    uintptr_t a = (uintptr_t)address, low = (uintptr_t)arena;
    if (a < low || a + n > low + ARENA) return -1;
    atomic_thread_fence(memory_order_seq_cst);
    memcpy(out, (void *)a, n);
    atomic_thread_fence(memory_order_seq_cst);
    return 0;
}
int sysctl(const int *mib, unsigned count, void *old, size_t *size, const void *nv, size_t ns) {
    (void)count; (void)nv; (void)ns;
    if (mib[2] == KERN_PROC_PROC) {
        struct kinfo_proc p = {sizeof p, 61, "SceAvCapture", "SceAvCaptureMain", 0, 0};
        if (old) memcpy(old, &p, sizeof p);
        *size = sizeof p;
    } else {
        struct kinfo_vmentry e = {sizeof e, (uintptr_t)arena, (uintptr_t)arena + ARENA, 3};
        if (old) memcpy(old, &e, sizeof e);
        *size = sizeof e;
    }
    return 0;
}
int sceKernelSendNotificationRequest(int a, void *request, size_t n, int b) {
    (void)a; (void)n; (void)b;
    printf("notification: %s\n", (char *)request + 45);
    return 0;
}

struct producer { unsigned char *ring; size_t size; uint32_t write, wraps; };
static void start_ring(struct producer *p, size_t at, size_t size, size_t object, uint32_t vtable, uint32_t id) {
    p->ring = arena + at;
    p->size = size;
    p->write = 16;
    p->wraps = 0;
    uint32_t h[4] = {(uint32_t)size, 16, 16, 0};
    memcpy(p->ring, h, 16);
    unsigned char *o = arena + HEAP + object;
    uint64_t address = (uintptr_t)p->ring, length = size, v = BASE + vtable;
    int fd = 7;
    memcpy(o + 8, &address, 8);
    memcpy(o + 0x10, &length, 8);
    memcpy(o + 0x18, &fd, 4);
    memcpy(o + 0xd0, &id, 4);
    atomic_thread_fence(memory_order_seq_cst);
    memcpy(o, &v, 8);
}
/* Skips what may not be split, as the writer in SceAvCapture does. */
static size_t whole(const struct producer *p, size_t offset, size_t length) {
    return p->size - offset < length ? 16 : offset;
}
static unsigned moved_prefixes, moved_metas, exact_ends, slow_wraps;
/* One record written the way SceAvCapture does it: reserve, fill, then publish. */
static void produce(struct producer *p, uint32_t meta_size, uint32_t data_max, const void *meta, const void *data,
                    uint32_t data_size) {
    size_t head = whole(p, p->write, 16);
    size_t meta_at = whole(p, head + 16, meta_size);
    size_t data_at = meta_at + meta_size;
    uint32_t reserve = (uint32_t)(data_max <= p->size - data_at ? data_at + data_max
                                                                : data_max - (p->size - data_at) + 16);
    memcpy(p->ring + 8, &reserve, 4);
    atomic_thread_fence(memory_order_seq_cst);
    uint32_t prefix[4] = {meta_size, data_max, 0, 0};
    memcpy(p->ring + head, prefix, 16);
    memcpy(p->ring + meta_at, meta, meta_size);
    size_t rounded = (data_size + 3) & ~3u, room = p->size - data_at;
    size_t first = data_size < room ? data_size : room;
    memcpy(p->ring + data_at, data, first);
    memcpy(p->ring + 16, (const char *)data + first, data_size - first);
    uint32_t next = (uint32_t)(rounded <= room ? data_at + rounded : rounded - room + 16);
    memcpy(p->ring + 8, &next, 4);
    if (next < p->write) {
        p->wraps++;
        memcpy(p->ring + 12, &p->wraps, 4);
        atomic_thread_fence(memory_order_seq_cst);
        if (p->wraps % 3 == 0) { usleep(2000); slow_wraps++; } /* the header looks a lap ahead */
    }
    memcpy(p->ring + head + 8, &data_size, 4);
    atomic_thread_fence(memory_order_seq_cst);
    memcpy(p->ring + 4, &next, 4);
    moved_prefixes += head != p->write;
    moved_metas += meta_at != head + 16;
    exact_ends += next == p->size;
    p->write = next;
}


/* ring places in the arena; their wrapper objects are in the first page(s) */
struct recording { struct producer video, audio; unsigned frames, sounds; int number; };
static unsigned char meta[0x480], data[0x54600], pcm[0xC000];

static void picture(struct recording *r, uint64_t clock) {
    uint32_t frame = r->frames++, width = 1920, height = 1080, size = 20000 + frame % 977 * 30;
    uint64_t pts = clock + 4004ULL * frame;
    memcpy(meta + 0x18, &pts, 8);
    memcpy(meta + 0x30, &frame, 4);
    memcpy(meta + 0x4c, &width, 4);
    memcpy(meta + 0x50, &height, 4);
    memset(data, 0x55, size);
    memcpy(data, frame % 30 ? "\x86\x00\x00\x00" : "\x82\x49\x83\x42", 4);
    data[4] = (unsigned char)r->number;
    memcpy(data + 5, &frame, 4);
    produce(&r->video, 0x480, 0x54600, meta, data, size);
}
static void sound(struct recording *r, uint64_t clock) {
    uint32_t n = r->sounds++;
    uint64_t pts = clock + 4800ULL * n;
    unsigned char am[16] = {0}, opus[240] = {0xFC};
    memcpy(am + 8, &pts, 8);
    opus[1] = (unsigned char)r->number;
    memcpy(opus + 2, &n, 4);
    produce(&r->audio, 16, 0x5e0, am, opus, sizeof opus);
}

static atomic_int stop;
static void *produce_all(void *unused) {
    (void)unused;
    static struct producer hevc, samples;
    static struct recording first = {.number = 1}, second = {.number = 2};
    start_ring(&hevc, 1 * MIB, 0x200000, 0x100, 0x298e0, 0xaaaaaa);
    start_ring(&samples, 4 * MIB, 0x60000, 0x200, 0x298e0, 0xbbbbbb);
    unsigned long long begin = now_us(), hevc_made = 0;
    uint64_t base = 1000000000;
    while (!atomic_load(&stop)) {
        unsigned long long t = now_us() - begin;
        uint64_t clock = t * 24 / 100; /* ticks of 240 kHz */
        for (; hevc_made <= t / 16683; hevc_made++) {
            static unsigned char other[0x480], bits[3000] = {0, 0, 0, 1, 0x02, 0x01};
            produce(&hevc, 0x480, 0x54600, other, bits, sizeof bits);
            produce(&samples, 16, 0xC000, other, pcm, 0xC000);
        }
        /* the first recording runs from 1 s to 5 s, the second from 8.5 s */
        struct recording *r = t >= 1000000 && t < 5000000 ? &first : t >= 8500000 ? &second : NULL;
        if (r) {
            unsigned long long from = r == &first ? 1000000 : 8500000;
            uint64_t start = base + from * 24 / 100;
            if (!r->frames && !r->sounds) {
                size_t at = r == &first ? 6 * MIB : 10 * MIB, object = r == &first ? 0x300 : 0x5000;
                start_ring(&r->video, at, 0x300000, object, 0x298e0, 0x100000u * (unsigned)r->number);
                start_ring(&r->audio, at + 0x300000, 0x20000, object + 0x100, 0x298e0, 0x100001u * (unsigned)r->number);
            }
            while (r->frames <= (t - from) / 16683) picture(r, start);
            while (r->sounds <= (t - from) / 20000) sound(r, start);
        }
        (void)clock;
        usleep(1000);
    }
    printf("produced %u %u pictures, %u %u sounds\n", first.frames, second.frames, first.sounds, second.sounds);
    return NULL;
}

int main(void) {
    /* A finished recording is still in memory when the source opens. */
    static struct recording old = {.number = 9};
    start_ring(&old.video, 14 * MIB, 0x100000, 0x8000, 0x298e0, 0x999999);
    start_ring(&old.audio, 15 * MIB + 0x40000, 0x20000, 0x8100, 0x298e0, 0x999998);
    for (int i = 0; i < 20; i++) picture(&old, 5000);
    for (int i = 0; i < 20; i++) sound(&old, 5000);
    pthread_t thread;
    pthread_create(&thread, NULL, produce_all, NULL);
    char error[160] = "";
    struct media *m = media_open(error, sizeof error);
    if (!m) { printf("open failed: %s\n", error); return 1; }
    uint64_t begin = now_us();
    while (now_us() - begin < 12000000) {
        struct media_packet p;
        int got = media_next(m, &p);
        if (got < 0) return 1;
        if (!got) continue;
        uint32_t number;
        memcpy(&number, p.data + (p.audio ? 2 : 5), 4);
        printf("packet %c %d %u %d %lld %llu\n", p.audio ? 'a' : 'v', p.data[p.audio ? 1 : 4], number, p.key,
               (long long)p.pts_us, (unsigned long long)(now_us() - begin));
    }
    struct media_status s;
    media_status(m, &s);
    printf("status %d %d %dx%d gaps %llu\n", s.video, s.audio, s.width, s.height, s.gaps);
    for (int i = 0; i < RINGS; i++)
        if (m->rings[i].used)
            printf("ring %06x kind %d lost %llu bad %llu\n", m->rings[i].id, m->rings[i].kind, m->rings[i].ring.lost,
                   m->rings[i].ring.bad);
    media_close(m);
    atomic_store(&stop, 1);
    pthread_join(thread, NULL);
    return 0;
}

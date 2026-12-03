/* Runs tools/shm_watch.c on the host against a pretend capture service: one memory arena
 * holding the wrapper objects and two rings that a producer thread fills in real time. */
#define BASE_DIR "build/watch-sim"
#define DURATION_US 9000000ULL
#define STOP_MARK_US 6000000ULL
#define main watch_main
#include "../tools/shm_watch.c"
#undef main
#include <stdatomic.h>

#define BASE 0x40000000ULL /* pretend program base */
#define ARENA (8 * 1024 * 1024)
static _Alignas(PAGE) unsigned char arena[ARENA];
#define HEAP 0
#define VIDEO_AT (1 * 1024 * 1024)
#define VIDEO_SIZE 0x200000
#define AUDIO_AT (4 * 1024 * 1024)
#define AUDIO_SIZE 0x60000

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

static atomic_int stop;
static unsigned video_made, audio_made;
static void *produce_all(void *unused) {
    (void)unused;
    static unsigned char meta[0x480], data[0x54600], pcm[0xC000];
    struct producer video, audio;
    usleep(1500000); /* the "recording" starts after the watcher */
    start_ring(&video, VIDEO_AT, VIDEO_SIZE, 0x100, 0x298e0, 0x111111);
    start_ring(&audio, AUDIO_AT, AUDIO_SIZE, 0x8100, 0x298e0, 0x222222);
    unsigned long long begin = now_us();
    while (!atomic_load(&stop)) {
        unsigned long long t = now_us() - begin;
        while (video_made <= t / 16683) {
            uint32_t frame = video_made, width = 1280, height = 720, size = 3000 + frame % 977 * 20;
            /* now and then the record is cut to meet the end of the ring in a chosen way */
            size_t left = video.size - video.write;
            uint32_t aim = frame % 3 == 0 ? 0x200 : frame % 3 == 1 ? 8 : 0; /* meta moves, prefix moves, exact end */
            if (t > 3000000) width = 1920, height = 1080;
            if (left > 0x480 + 16 + 40000 && left < 0x480 + 16 + 100000) size = (uint32_t)(left - 16 - 0x480 - aim);
            else if (t > 3000000 && left >= 0x480 + 16 + 100000) size += 20000;
            uint64_t pts = 1000000 + 4004ULL * frame;
            memcpy(meta + 0x18, &pts, 8);
            memcpy(meta + 0x30, &frame, 4);
            memcpy(meta + 0x4c, &width, 4);
            memcpy(meta + 0x50, &height, 4);
            memset(data, 0x55, size);
            memcpy(data, frame % 120 ? "\0\0\0\1\x02\x01" : "\0\0\0\1\x28\x01", 6);
            produce(&video, 0x480, 0x54600, meta, data, size);
            video_made++;
        }
        while (audio_made <= t / 21333) {
            uint64_t pts = 5120ULL * audio_made;
            unsigned char am[16] = {0};
            memcpy(am + 8, &pts, 8);
            for (int s = 0; s < 1024 * 12; s++) {
                float v = s % 12 == 0 ? 0.5f : s % 12 == 1 ? 0.25f : 0;
                memcpy(pcm + 4 * s, &v, 4);
            }
            produce(&audio, 16, 0xC000, am, pcm, 0xC000);
            audio_made++;
        }
        usleep(1000);
    }
    return NULL;
}

int main(void) {
    mkdir("build", 0755);
    pthread_t t;
    pthread_create(&t, NULL, produce_all, NULL);
    int result = watch_main();
    atomic_store(&stop, 1);
    pthread_join(t, NULL);
    printf("produced video %u audio %u\n", video_made, audio_made);
    printf("moved prefixes %u metas %u exact ends %u slow wraps %u\n", moved_prefixes, moved_metas, exact_ends, slow_wraps);
    return result;
}

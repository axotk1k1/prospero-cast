/* One-shot, strictly read-only snapshot of the capture service's shared memory. Run it
 * while the console's own video clip recording is active.
 *
 * SceAvCapture creates these buffers with shm_open(SHM_ANON): "shm_image", "shm_scap" and
 * "shm_ucap" are not openable names, and a client gets the descriptor over a local socket.
 * This program connects to nothing, opens no shared object or event flag and sends no IPMI
 * message. It reads the two services' memory through the debug service (mdbg_copyout),
 * without attaching to or stopping them. The buffers are located through the service's own
 * C++ objects, recognised by their vtable addresses (firmware 12.40 only).
 *
 * Its only writes are its own files under /data/ps5-stream. Every line of the report is
 * synced before the next step. The output holds game picture, sound and Sony data: keep it
 * private. */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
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
#ifndef KERN_PROC_FILEDESC
#define KERN_PROC_FILEDESC 33
#endif
#define BASE_DIR "/data/ps5-stream"
#define FOLDER BASE_DIR "/shm_dump"
#define REPORT BASE_DIR "/shm_report.txt"
#define FIRMWARE 0x1240
#define PAGE 0x4000
#define HEAD 0x10000ULL
#define SPAN_MIN 0x10000ULL
#define SPAN_MAX (64ULL * 1024 * 1024)
#define TOTAL_MAX (512ULL * 1024 * 1024)
#define BAD_RUN 8 /* consecutive unreadable pages after which a region is abandoned */
#define REGIONS 256
#define OBJECT_BYTES 0xe0

static int report = -1, list_fd = -1;
static unsigned files;
static unsigned long long total;
static unsigned char page[PAGE];

static void line_to(int fd, const char *format, va_list ap) {
    char line[1400];
    int n = vsnprintf(line, sizeof line - 1, format, ap);
    if (n < 0 || fd < 0) return;
    if ((size_t)n > sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    if (write(fd, line, (size_t)n) == n) fsync(fd);
}
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    line_to(report, format, ap);
    va_end(ap);
}
static void put(int fd, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void put(int fd, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    line_to(fd, format, ap);
    va_end(ap);
}
static void notify(const char *text) {
    struct { char reserved[45]; char message[3075]; } request;
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    memset(&request, 0, sizeof request);
    snprintf(request.message, sizeof request.message, "%s", text);
    sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
}
static unsigned long long now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000ULL + (unsigned long long)t.tv_nsec / 1000;
}

static int create(const char *path) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0) say("cannot create %s", path);
    return fd;
}
static void save(const char *path, const void *data, size_t size) {
    int fd = create(path);
    if (fd < 0) return;
    if (write(fd, data, size) == (ssize_t)size) files++;
    else say("write failed: %s", path);
    fsync(fd);
    close(fd);
}

static char *query(int what, int pid, size_t *size) {
    int mib[4] = {CTL_KERN, KERN_PROC, what, pid};
    *size = 0;
    if (sysctl(mib, 4, NULL, size, NULL, 0) || !*size) return NULL;
    *size += *size / 3;
    char *buffer = malloc(*size);
    if (buffer && sysctl(mib, 4, buffer, size, NULL, 0)) { free(buffer); return NULL; }
    return buffer;
}

struct entry { uint64_t start, end, offset; int type, flags, prot, refs, shadows, resident; char path[128]; };
struct service {
    const char *name, *tag;
    pid_t pid;
    struct entry *map;
    size_t count;
};

static int read_map(struct service *s, int text) {
    size_t size;
    say("%s: reading memory map", s->name);
    char *raw = query(KERN_PROC_VMMAP, s->pid, &size);
    if (!raw) { say("%s: memory map not readable", s->name); return -1; }
    char path[256];
    snprintf(path, sizeof path, FOLDER "/vmmap_%s.raw", s->tag);
    save(path, raw, size);
    s->map = calloc(size / 8 + 1, sizeof *s->map);
    put(text, "== %s pid %d", s->name, (int)s->pid);
    put(text, "start end size prot type flags offset refs shadow resident path");
    for (size_t at = 0; s->map && at + sizeof(int) <= size;) {
        struct kinfo_vmentry k;
        int length;
        memcpy(&length, raw + at, sizeof length);
        if (length <= 0 || at + (size_t)length > size) break;
        memset(&k, 0, sizeof k);
        memcpy(&k, raw + at, (size_t)length < sizeof k ? (size_t)length : sizeof k);
        at += (size_t)length;
        struct entry *e = &s->map[s->count++];
        *e = (struct entry){k.kve_start, k.kve_end, k.kve_offset, k.kve_type, k.kve_flags,
                            k.kve_protection, k.kve_ref_count, k.kve_shadow_count, k.kve_resident, {0}};
        snprintf(e->path, sizeof e->path, "%.120s", k.kve_path);
        put(text, "0x%llx 0x%llx 0x%llx %c%c%c(0x%x) %d 0x%x 0x%llx %d %d %d %s",
            (unsigned long long)e->start, (unsigned long long)e->end, (unsigned long long)(e->end - e->start),
            e->prot & 1 ? 'r' : '-', e->prot & 2 ? 'w' : '-', e->prot & 4 ? 'x' : '-', e->prot, e->type, e->flags,
            (unsigned long long)e->offset, e->refs, e->shadows, e->resident, e->path);
    }
    free(raw);
    say("%s: %zu map entries", s->name, s->count);
    return 0;
}

/* True when [from, from+size) is covered without gaps by entries the CPU may read. */
static int readable(const struct service *s, uint64_t from, uint64_t size) {
    uint64_t at = from, end = from + size;
    for (size_t i = 0; i < s->count && at < end; i++)
        if (s->map[i].start <= at && at < s->map[i].end) {
            if (!(s->map[i].prot & 1)) return 0;
            at = s->map[i].end;
        }
    return at >= end;
}

/* Copies one page or less; unreadable data becomes zeros. */
static int peek(pid_t pid, uint64_t address, void *out, size_t n) {
    if (!mdbg_copyout(pid, (intptr_t)address, out, n)) return 0;
    memset(out, 0, n);
    return -1;
}

static void copy_region(pid_t pid, uint64_t from, uint64_t size, const char *path) {
    if (total + size > TOTAL_MAX) { say("skip %s: total size limit", path); return; }
    say("reading 0x%llx size 0x%llx -> %s", (unsigned long long)from, (unsigned long long)size, path);
    int fd = create(path);
    if (fd < 0) return;
    unsigned failed = 0, run = 0;
    uint64_t done = 0;
    while (done < size) {
        size_t n = size - done < PAGE ? (size_t)(size - done) : PAGE;
        if (peek(pid, from + done, page, n)) {
            say("  unreadable page 0x%llx", (unsigned long long)(from + done));
            failed++;
            if (++run >= BAD_RUN) { say("  giving up on this region"); break; }
        } else run = 0;
        if (write(fd, page, n) != (ssize_t)n) { say("  write failed"); break; }
        done += n;
    }
    fsync(fd);
    close(fd);
    total += done;
    files++;
    say("  0x%llx bytes, %u unreadable pages", (unsigned long long)done, failed);
}

struct region { const struct service *s; uint64_t start, size; char name[48]; int named; unsigned char *head[2]; unsigned long long when[2]; };
static struct region regions[REGIONS];
static size_t region_count;

static void add_region(const struct service *s, uint64_t start, uint64_t size, const char *name, int named) {
    for (size_t i = 0; i < region_count; i++)
        if (regions[i].s == s && start >= regions[i].start && start + size <= regions[i].start + regions[i].size) return;
    if (region_count == REGIONS) { say("region table full, skipping 0x%llx", (unsigned long long)start); return; }
    struct region *r = &regions[region_count++];
    r->s = s;
    r->start = start;
    r->size = size;
    r->named = named;
    snprintf(r->name, sizeof r->name, "%s_%s", s->tag, name);
}

/* SceAvCapture's wrapper objects, by the offset of their vtable in its program image.
 * Common layout: vtable, +8 mapping address, +0x10 mapping size, +0x18 descriptor. */
static const struct kind { uint32_t vtable, id_at; const char *name; } KINDS[] = {
    {0x298e0, 0xd0, "scap"}, {0x29900, 0x88, "image"}, {0x29940, 0x90, "ucap"},
};

static void examine_object(struct service *s, const struct kind *k, uint64_t at) {
    unsigned char o[OBJECT_BYTES];
    /* In two steps, so that an object next to an unmapped page does not cross it. */
    size_t first = PAGE - (size_t)(at % PAGE);
    if (first > sizeof o) first = sizeof o;
    if (peek(s->pid, at, o, first)) return;
    if (first < sizeof o) peek(s->pid, at + first, o + first, sizeof o - first);
    uint64_t address, size;
    int32_t descriptor;
    uint32_t id;
    memcpy(&address, o + 8, 8);
    memcpy(&size, o + 0x10, 8);
    memcpy(&descriptor, o + 0x18, 4);
    memcpy(&id, o + k->id_at, 4);
    int mapped = address != 0 && address != UINT64_MAX && !(address % PAGE) && size && size <= SPAN_MAX
                 && readable(s, address, size);
    say("object %s at 0x%llx: id 0x%06x address 0x%llx size 0x%llx fd %d%s", k->name, (unsigned long long)at, id,
        (unsigned long long)address, (unsigned long long)size, descriptor, mapped ? "" : " (not mapped, ignored)");
    put(list_fd, "shm_%s_%06x object 0x%llx address 0x%llx size 0x%llx fd %d mapped %d", k->name, id,
        (unsigned long long)at, (unsigned long long)address, (unsigned long long)size, descriptor, mapped);
    if (!strcmp(k->name, "ucap")) put(list_fd, "/evf_ucap_%06x (name derived from the id; not opened)", id);
    for (size_t i = 0; i < sizeof o; i += 32) {
        char hex[100];
        size_t n = 0;
        for (size_t j = 0; j < 32; j++) n += (size_t)snprintf(hex + n, sizeof hex - n, "%02x%s", o[i + j], j % 8 == 7 ? " " : "");
        put(list_fd, "  +%02zx %s", i, hex);
    }
    if (mapped) {
        char name[32];
        snprintf(name, sizeof name, "%s_%06x", k->name, id);
        add_region(s, address, size, name, 1);
    }
}

static void find_objects(struct service *s) {
    uint32_t handle = 0;
    uint64_t base = (uint64_t)kernel_dynlib_mapbase_addr(s->pid, handle);
    say("%s: program base 0x%llx", s->name, (unsigned long long)base);
    if (!base) return;
    for (size_t i = 0; i < s->count; i++) {
        const struct entry *e = &s->map[i];
        uint64_t size = e->end - e->start;
        if ((e->prot & 3) != 3 || size > SPAN_MAX) continue;
        say("searching objects in 0x%llx size 0x%llx", (unsigned long long)e->start, (unsigned long long)size);
        unsigned run = 0;
        for (uint64_t a = e->start; a < e->end; a += PAGE) {
            static uint64_t words[PAGE / 8];
            if (peek(s->pid, a, words, PAGE)) {
                if (++run >= BAD_RUN) break;
                continue;
            }
            run = 0;
            for (size_t w = 0; w < PAGE / 8; w++)
                for (size_t k = 0; k < sizeof KINDS / sizeof *KINDS; k++)
                    if (words[w] == base + KINDS[k].vtable) examine_object(s, &KINDS[k], a + w * 8);
        }
    }
}

/* Every other readable data mapping of a plausible buffer size. */
static void find_candidates(const struct service *s) {
    for (size_t i = 0; i < s->count; i++) {
        const struct entry *e = &s->map[i];
        uint64_t size = e->end - e->start;
        if (!(e->prot & 1) || (e->prot & 4) || size < SPAN_MIN || size > SPAN_MAX) continue;
        /* The recorder's own service is dumped whole; elsewhere only objects with
         * more than one reference, which is what a shared mapping looks like. */
        if (strcmp(s->tag, "avc") && e->refs < 2) continue;
        add_region(s, e->start, size, "map", 0);
    }
}

/* Open descriptors, to count shared memory objects. The raw records are kept too. */
static void descriptors(const struct service *s) {
    size_t size;
    say("%s: reading descriptor table", s->name);
    char *raw = query(KERN_PROC_FILEDESC, s->pid, &size);
    if (!raw) { say("%s: descriptor table not readable", s->name); return; }
    char path[256];
    snprintf(path, sizeof path, FOLDER "/filedesc_%s.raw", s->tag);
    save(path, raw, size);
    for (size_t at = 0; at + sizeof(int) <= size;) {
        int length;
        memcpy(&length, raw + at, sizeof length);
        if (length <= 0 || at + (size_t)length > size) break;
        static struct kinfo_file f;
        memset(&f, 0, sizeof f);
        memcpy(&f, raw + at, (size_t)length < sizeof f ? (size_t)length : sizeof f);
        at += (size_t)length;
        if (f.kf_type == KF_TYPE_SHM)
            put(list_fd, "%s descriptor %d is shared memory, path '%.200s'", s->name, f.kf_fd, f.kf_path);
    }
    free(raw);
}

static void take_heads(int pass) {
    for (size_t i = 0; i < region_count; i++) {
        struct region *r = &regions[i];
        size_t size = r->size < HEAD ? (size_t)r->size : (size_t)HEAD;
        r->head[pass] = malloc(size);
        if (!r->head[pass]) continue;
        say("head %d: 0x%llx %s", pass + 1, (unsigned long long)r->start, r->name);
        r->when[pass] = now_us();
        for (size_t at = 0; at < size; at += PAGE)
            peek(r->s->pid, r->start + at, r->head[pass] + at, size - at < PAGE ? size - at : PAGE);
    }
}

static void region_path(char *out, size_t max, const struct region *r, const char *suffix) {
    snprintf(out, max, FOLDER "/shm_%s_%llx_%llx%s.bin", r->name, (unsigned long long)r->start,
             (unsigned long long)r->size, suffix);
}

int main(void) {
    mkdir(BASE_DIR, 0700);
    mkdir(FOLDER, 0700);
    report = open(REPORT, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (report < 0) { notify("SHM dump: cannot write " REPORT); return 1; }
    uint32_t firmware = kernel_get_fw_version();
    say("shm dump, firmware 0x%08x", firmware);
    notify("SHM dump started (read only)");
    int text = create(FOLDER "/vmmap.txt");
    list_fd = create(FOLDER "/shm_objects.txt");
    if (text >= 0) files++;
    if (list_fd >= 0) files++;

    static struct service services[] = {{"SceAvCapture", "avc", 0, NULL, 0}, {"SceGameLiveStre", "gls", 0, NULL, 0}};
    size_t size;
    char *list = query(KERN_PROC_PROC, 0, &size);
    for (size_t at = 0; list && at + sizeof(int) <= size;) {
        const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
        if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
        at += (size_t)p->ki_structsize;
        /* Consumer ids may turn out to be process ids, so name them all. */
        say("process %d %s / %s", (int)p->ki_pid, p->ki_comm, p->ki_tdname);
        for (size_t i = 0; i < 2; i++)
            if (!services[i].pid && (strstr(p->ki_comm, services[i].name) || strstr(p->ki_tdname, services[i].name)))
                services[i].pid = p->ki_pid;
    }
    free(list);

    for (size_t i = 0; i < 2; i++) {
        struct service *s = &services[i];
        if (!s->pid) { say("%s is not running", s->name); continue; }
        if (read_map(s, text)) continue;
        descriptors(s);
    }
    struct service *recorder = &services[0];
    if (recorder->count) {
        if ((firmware >> 16) == FIRMWARE) find_objects(recorder);
        else say("unknown firmware: object search skipped");
    }
    size_t named = region_count;
    say("%zu named buffers found", named);
    for (size_t i = 0; i < 2; i++)
        if (services[i].count) find_candidates(&services[i]);
    say("%zu regions selected", region_count);

    /* Two heads of every region about 200 ms apart, before the slow full copies. */
    take_heads(0);
    unsigned long long first = region_count ? regions[0].when[0] : now_us();
    while (now_us() - first < 200000) usleep(5000);
    take_heads(1);
    for (size_t i = 0; i < region_count; i++) {
        struct region *r = &regions[i];
        size_t head = r->size < HEAD ? (size_t)r->size : (size_t)HEAD;
        char path[256];
        for (int pass = 0; pass < 2; pass++) {
            if (!r->head[pass]) continue;
            region_path(path, sizeof path, r, pass ? "_t2" : "_t1");
            say("%s taken at %llu us", path, r->when[pass]);
            save(path, r->head[pass], head);
            free(r->head[pass]);
        }
    }
    /* Named buffers come first in the table, so the size limit cannot crowd them out. */
    for (size_t i = 0; i < region_count; i++) {
        char path[256];
        region_path(path, sizeof path, &regions[i], "");
        copy_region(regions[i].s->pid, regions[i].start, regions[i].size, path);
    }
    for (size_t i = 0; i < region_count; i++) {
        if (!regions[i].named) continue;
        char path[256];
        region_path(path, sizeof path, &regions[i], "_full2");
        copy_region(regions[i].s->pid, regions[i].start, regions[i].size, path);
    }

    say("finished: %u files, %zu named buffers, %llu bytes of memory copied", files, named, total);
    if (text >= 0) close(text);
    if (list_fd >= 0) close(list_fd);
    close(report);
    char message[200];
    snprintf(message, sizeof message, "SHM dump finished: %u files, %zu named buffers\n" FOLDER "/", files, named);
    notify(message);
    return 0;
}

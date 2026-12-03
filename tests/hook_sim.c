/* Runs src/pad_hook.c on the host against a pretend game in this process: a module with an
 * .eh_frame, import entries that hold the two pad functions, and a "game" that calls through
 * them, so that the placed instructions really run. The search runs on its own thread, as on
 * the console: the steps below wait for it in real time. */
#include "../src/game.c"
#include "../src/pad_hook.c"
#include <assert.h>
#include <stdarg.h>
#include <unistd.h>

void log_line(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vprintf(format, ap);
    va_end(ap);
    putchar('\n');
}
void notify(const char *ru, const char *en) { (void)ru; log_line("%s", en); }

#define SIZE 0x100000
static uint8_t *image;
#define EH_AT 0x20000
#define EH_SIZE 0x20000
#define DATA_AT 0x80000
static uint32_t real_buttons;
static int game_alive = 1, writes_after_exit;
static struct game_module record;
static uint64_t head;
static int64_t now_ms_sim(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int real_read(int handle, uint8_t *data) {
    memset(data, 0x11, 0x78);
    memcpy(data, &real_buttons, 4);
    return handle == 7 ? 0 : -1;
}
/* scePadRead: fills `count` entries, the newest last; answers how many. */
static uint32_t older_buttons;
static int real_read_many(int handle, uint8_t *data, int count) {
    if (handle != 7) return -1;
    int n = count < 3 ? count : 3;
    for (int i = 0; i < n; i++) {
        memset(data + i * 0x78, 0x11, 0x78);
        memcpy(data + i * 0x78, i == n - 1 ? &real_buttons : &older_buttons, 4);
    }
    return n;
}
static atomic_int stall; /* the kernel does not answer */

intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle) { (void)pid; (void)handle; return (intptr_t)image; }
int kernel_dynlib_handle(pid_t pid, const char *name, uint32_t *handle) { (void)pid; (void)name; *handle = 5; return 0; }
intptr_t kernel_dynlib_dlsym(pid_t pid, uint32_t handle, const char *symbol) {
    (void)pid; (void)handle;
    while (atomic_load(&stall)) usleep(1000);
    return !strcmp(symbol, "scePadRead") ? (intptr_t)real_read_many : (intptr_t)real_read;
}
intptr_t kernel_get_proc(pid_t pid) { (void)pid; return (intptr_t)&head - PROC_MODULES; }
int32_t kernel_copyout(intptr_t address, void *out, size_t n) { memcpy(out, (void *)address, n); return 0; }
int kernel_proc_copyout(pid_t pid, intptr_t address, void *out, size_t n) {
    (void)pid;
    if ((uint8_t *)address < image || (uint8_t *)address + n > image + SIZE) return -1;
    memcpy(out, (void *)address, n);
    return 0;
}
int kernel_proc_copyin(pid_t pid, const void *data, intptr_t address, size_t n) {
    (void)pid;
    if (!game_alive) writes_after_exit++;
    if ((uint8_t *)address < image || (uint8_t *)address + n > image + SIZE) return -1;
    memcpy((void *)address, data, n);
    return 0;
}
int kernel_get_vmem_protection(pid_t pid, intptr_t address, size_t n) { (void)pid; (void)address; (void)n; return 7; }
int kernel_mprotect(pid_t pid, intptr_t address, size_t n, int protection) {
    (void)pid; (void)address; (void)n; (void)protection;
    return 0;
}
int sysctl(const int *mib, unsigned count, void *old, size_t *size, const void *nv, size_t ns) {
    (void)count; (void)nv; (void)ns;
    if (mib[2] == KERN_PROC_VMMAP) {
        struct kinfo_vmentry e = {sizeof e, (uintptr_t)image + DATA_AT, (uintptr_t)image + DATA_AT + 0x8000, 1};
        if (old) memcpy(old, &e, sizeof e);
        *size = sizeof e;
    } else {
        struct kinfo_proc p = {sizeof p, 90, "eboot.bin", "main", 0, 2};
        if (!game_alive) { if (mib[2] == KERN_PROC_PID) return -1; *size = 0; return 0; }
        if (old) memcpy(old, &p, sizeof p);
        *size = sizeof p;
    }
    return 0;
}

typedef int (*read_fn)(int, uint8_t *);
typedef int (*read_many_fn)(int, uint8_t *, int);
static uint64_t *import, *import_many;
/* Polls as the controller thread does, n times a second of pretend time apart, giving the
 * search thread real time between them. */
static void polls(int n, int64_t *now, uint32_t combo, uint32_t *buttons) {
    for (int i = 0; i < n; i++) {
        (void)pad_hook_read(1, 0, combo, *now += 1000, buttons);
        usleep(3000);
    }
}
/* As frame, through scePadRead: the newest entry's buttons, and every entry's. */
static uint32_t frames(uint32_t pressed, uint8_t *data, uint32_t *first) {
    real_buttons = pressed;
    memset(data, 0x5a, 4 * 0x78);
    assert(((read_many_fn)*import_many)(7, data, 4) == 3);
    assert(data[3 * 0x78] == 0x5a && data[3 * 0x78 + 4] == 0x5a); /* the entry not filled is not written */
    uint32_t got;
    memcpy(first, data, 4);
    memcpy(&got, data + 2 * 0x78, 4);
    return got;
}
/* One frame of the game: what it is handed. */
static uint32_t frame(uint32_t pressed, uint8_t *data) {
    real_buttons = pressed;
    assert(((read_fn)*import)(7, data) == 0);
    uint32_t got;
    memcpy(&got, data, 4);
    return got;
}

int main(void) {
    image = mmap(NULL, SIZE + GAME_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(image != MAP_FAILED);
    image = (uint8_t *)(((uintptr_t)image + GAME_PAGE - 1) & ~(uintptr_t)(GAME_PAGE - 1)); /* modules start on a page */
    record.mapbase = (uintptr_t)image;
    record.mapsize = SIZE;
    record.eh_frame = (uintptr_t)image + EH_AT;
    record.eh_frame_size = EH_SIZE;
    head = (uintptr_t)&record;
    import = (uint64_t *)(image + DATA_AT + 0x4008);
    *import = (uintptr_t)real_read;
    import_many = (uint64_t *)(image + DATA_AT + 0x4010);
    *import_many = (uintptr_t)real_read_many;

    uint32_t buttons = 0, combo = 0x100c00; /* L1 + R1 + touchpad */
    uint8_t data[0x78];
    int64_t now = 1000;
    assert(pad_hook_read(0, 0, combo, now, &buttons) == -1 && *import == (uintptr_t)real_read); /* off: untouched */
    for (; now < 30000; now += 1000) assert(pad_hook_read(1, 0, combo, now, &buttons) == -1);
    assert(*import == (uintptr_t)real_read); /* the game is given time to load */
    polls(30, &now, combo, &buttons);
    assert(*import != (uintptr_t)real_read && *import_many != (uintptr_t)real_read_many);

    assert(frame(0x4000, data) == 0x4000 && data[4] == 0x11); /* passes through */
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && buttons == 0x4000);
    assert(frame(0x100c00, data) == 0 && data[4] == 0x80 && data[8] == 0 && data[9] == 0); /* the shortcut is hidden */
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && buttons == 0x100c00);
    assert(frame(0x80100c00u, data) == 0x80000000u);
    assert(frame(0x0c00, data) == 0x0c00 && frame(0x0c80, data) == 0x0c80); /* not all of it, or another */
    /* a new choice reaches the running hook */
    const uint32_t others[] = {0x0c20, 0x0c80, 0x0c10, 0x0c40, 0x100c00};
    for (int i = 0; i < 5; i++) {
        combo = others[i];
        frame(0, data);
        assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0);
        assert(frame(combo, data) == 0);
        assert(frame(others[(i + 1) % 5], data) == others[(i + 1) % 5]);
    }

    frame(0, data);
    assert(pad_hook_read(1, 1, combo, now += 20, &buttons) == 0); /* the overlay is open */
    assert(frame(0x4000, data) == 0 && data[4] == 0x80);
    assert(pad_hook_read(1, 1, combo, now += 20, &buttons) == 0 && buttons == 0x4000);
    for (int i = 0; i < MASK_CALLS; i++) frame(0x4000, data); /* the payload stops asking */
    assert(data[52] == 0); /* no touches either */
    assert(frame(0x4000, data) == 0x4000);
    assert(pad_hook_read(1, 1, combo, now += 20, &buttons) == 0 && frame(0x20, data) == 0);
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && frame(0x20, data) == 0x20);

    assert(pad_hook_read(1, 0, combo, now += 1000, &buttons) == 0);
    assert(pad_hook_read(1, 0, combo, now += 1000, &buttons) == -1); /* the game stopped reading */

    /* scePadRead: every entry handed back is at rest while the shortcut is down */
    uint8_t many[4 * 0x78];
    uint32_t first;
    older_buttons = 0x4000;
    assert(frames(0x20, many, &first) == 0x20 && first == 0x4000); /* passes through */
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && buttons == 0x20);
    assert(frames(combo, many, &first) == 0 && first == 0 && many[0x78 + 4] == 0x80 && many[2 * 0x78 + 52] == 0);
    assert(pad_hook_read(1, 1, combo, now += 20, &buttons) == 0); /* the overlay is open */
    assert(frames(0x40, many, &first) == 0 && first == 0);
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && buttons == 0x40);
    for (int i = 0; i < MASK_CALLS; i++) frames(0x40, many, &first);
    assert(frames(0x40, many, &first) == 0x40 && first == 0x4000);
    older_buttons = 0;

    memset(&h, 0, sizeof h); /* the payload is replaced; the hook is still in the game */
    polls(40, &now, combo, &buttons);
    frame(0x10, data);
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && buttons == 0x10);

    /* An earlier version's hook, in its own cave: its entry is given back, then this one goes in. */
    assert(pad_hook_read(0, 0, combo, now += 20, &buttons) == -1 && *import == (uintptr_t)real_read);
    uint64_t old_cave = (record.eh_frame + record.eh_frame_size - OLD_CAVE_BELOW) & ~15ull;
    struct old_box *old = (struct old_box *)(old_cave + OLD_BOX_AT);
    *old = (struct old_box){OLD_MAGIC, (uintptr_t)real_read, 0, 0, 0, combo};
    *import = old_cave;
    memset(&h, 0, sizeof h);
    polls(40, &now, combo, &buttons);
    assert(!old->magic && *import == h.cave);
    frame(0x40, data);
    assert(pad_hook_read(1, 0, combo, now += 20, &buttons) == 0 && buttons == 0x40);

    /* A search that the kernel does not answer: the controller thread keeps coming back. */
    assert(pad_hook_read(0, 0, combo, now += 20, &buttons) == -1 && *import == (uintptr_t)real_read);
    atomic_store(&stall, 1);
    for (int i = 0; i < 100; i++) {
        int64_t from = now_ms_sim();
        (void)pad_hook_read(1, 0, combo, now += 1000, &buttons);
        assert(now_ms_sim() - from < 100);
    }
    assert(atomic_load(&job.state) == RUNNING && *import == (uintptr_t)real_read);
    assert(pad_hook_read(0, 0, combo, now += 20, &buttons) == -1); /* switched off meanwhile */
    atomic_store(&stall, 0);
    while (atomic_load(&job.state) == RUNNING) usleep(1000);
    (void)pad_hook_read(0, 0, combo, now += 20, &buttons);
    assert(*import == (uintptr_t)real_read && *import_many == (uintptr_t)real_read_many); /* nothing left in */

    assert(pad_hook_read(0, 0, combo, now += 20, &buttons) == -1 && *import == (uintptr_t)real_read); /* given back */
    polls(40, &now, combo, &buttons);
    assert(*import != (uintptr_t)real_read);
    game_alive = 0;
    (void)pad_hook_read(1, 1, combo, now += 20, &buttons);
    pad_hook_remove();
    assert(!writes_after_exit);
    puts("all checks passed");
    return 0;
}

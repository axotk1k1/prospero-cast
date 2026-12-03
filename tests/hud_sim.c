/* The menu's picture and the video hooks, on the host: a pretend game registers a linear
 * buffer and flips through its import entries, so that the placed instructions really run.
 * With a file name as argument the picture is also written there (PPM). */
#include "../src/game.c"
#include "../src/hud.c"
#include "../src/video_overlay.c"
#include <assert.h>
#include <sched.h>
#include <sys/stat.h>
#include <stdarg.h>

void log_line(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    vprintf(format, ap);
    va_end(ap);
    putchar('\n');
}
struct config config_get(void) { struct config c = {0}; return c; }

#define ARENA 0x1000000
#define EH_AT 0x20000
#define EH_SIZE 0x20000
#define DATA_AT 0x80000
#define FB_AT 0x100000
static uint8_t *arena;
static struct game_module record, driver; /* the game, and a graphics library it loaded */
static uint64_t head;
static int alive = 1, writes_after_exit, outside;
static int flips_seen, registered, last_index;
static int64_t last_arg;

static int real_flip(int handle, int index, int mode, int64_t arg) {
    assert(handle == 3 && mode == 1);
    last_index = index;
    last_arg = arg;
    flips_seen++;
    return 7;
}
static int real_register(int handle, int set, int first, const void *buffers, int count, const void *attribute,
                         int category, void *option) {
    assert(handle == 3 && set == 0 && first == 0 && buffers && count == 2 && attribute && category == 5 &&
           option == (void *)0x1234);
    registered++;
    return 9;
}
static int old_registered;
static int real_register1(int handle, int first, void *const *addresses, int count, const void *attribute) {
    assert(handle == 3 && first == 0 && addresses && count == 2 && attribute);
    old_registered++;
    return 11;
}
static void real_gnm(void) {}
#define DRIVER_AT 0xa0000
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle) {
    (void)pid;
    return (intptr_t)arena + (handle == 6 ? DRIVER_AT : 0);
}
int kernel_dynlib_handle(pid_t pid, const char *name, uint32_t *handle) {
    (void)pid;
    if (!strcmp(name, "libSceAgc.sprx")) return -1;
    *handle = strcmp(name, "libSceGnmDriver.sprx") ? 5 : 6;
    return 0;
}
intptr_t kernel_dynlib_dlsym(pid_t pid, uint32_t handle, const char *symbol) {
    (void)pid; (void)handle;
    if (!strcmp(symbol, "sceVideoOutSubmitFlip")) return (intptr_t)real_flip;
    if (!strcmp(symbol, "sceVideoOutRegisterBuffers2")) return (intptr_t)real_register;
    if (!strcmp(symbol, "sceVideoOutRegisterBuffers")) return (intptr_t)real_register1;
    return (intptr_t)real_gnm;
}
intptr_t kernel_get_proc(pid_t pid) { (void)pid; return (intptr_t)&head - PROC_MODULES; }
int32_t kernel_copyout(intptr_t address, void *out, size_t n) { memcpy(out, (void *)address, n); return 0; }
static int inside(intptr_t a, size_t n) { return (uint8_t *)a >= arena && (uint8_t *)a + n <= arena + ARENA; }
int kernel_proc_copyout(pid_t pid, intptr_t address, void *out, size_t n) {
    (void)pid;
    if (!inside(address, n)) return -1;
    memcpy(out, (void *)address, n);
    return 0;
}
int kernel_proc_copyin(pid_t pid, const void *data, intptr_t address, size_t n) {
    (void)pid;
    if (!alive) writes_after_exit++;
    if (!inside(address, n)) { outside++; return -1; }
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
        struct kinfo_vmentry e[3] = {{sizeof *e, (uintptr_t)arena + DATA_AT, (uintptr_t)arena + DATA_AT + 0x8000, 1},
                                     {sizeof *e, (uintptr_t)arena + DRIVER_AT, (uintptr_t)arena + DRIVER_AT + 0x4000, 1},
                                     {sizeof *e, (uintptr_t)arena + FB_AT, (uintptr_t)arena + ARENA, 3}};
        if (old) memcpy(old, e, sizeof e);
        *size = sizeof e;
    } else {
        struct kinfo_proc p = {sizeof p, 90, "eboot.bin", "main", 0, 2};
        if (!alive) { if (mib[2] == 1) return -1; *size = 0; return 0; }
        if (old) memcpy(old, &p, sizeof p);
        *size = sizeof p;
    }
    return 0;
}

typedef int (*flip_fn)(int, int, int, int64_t);
typedef int (*register_fn)(int, int, int, const void *, int, const void *, int, void *);
static uint64_t *flip_import, *register_import;
static atomic_int game_stop;
static void *game(void *unused) {
    (void)unused;
    while (!atomic_load(&game_stop)) {
        assert(((flip_fn)*flip_import)(3, 1, 1, 0x123456789a) == 7 && last_index == 1 && last_arg == 0x123456789a);
        usleep(2000);
    }
    return NULL;
}
static void steps(int enabled, int n) {
    for (int i = 0; i < n; i++) {
        int pause = step(enabled, now_us());
        usleep(pause > 1000 ? 1000 : (useconds_t)pause);
    }
}

int main(int argc, char **argv) {
    static uint32_t image[HUD_WIDTH * HUD_HEIGHT];
    struct hud h = {.state = "LIVE", .format = "VP9 1080P60", .uptime = 3725, .mbps = 18.2, .video = 1, .audio = 1,
                    .tiles = {"Stop Stream", "Pause Stream", "Private", "Link / QR", "Telemetry", "Quit ELF"},
                    .selected = 1, .hotkey = "L1+R1+Touchpad"};
    hud_render(&h, image);
    assert(!(image[0] >> 24));                                   /* the corner is the game's */
    assert((image[120 * HUD_WIDTH + 480] >> 24) > 0x80);          /* the panel */
    assert((image[75 * HUD_WIDTH + 250] & 0xffffff) == CYAN);     /* the chosen tile's rim */
    assert((image[75 * HUD_WIDTH + 95] & 0xffffff) != CYAN);
    static uint32_t other[HUD_WIDTH * HUD_HEIGHT];
    h.selected = 0;
    hud_render(&h, other);
    assert(memcmp(image, other, sizeof image) && (other[75 * HUD_WIDTH + 95] & 0xffffff) == CYAN);
    h.confirm = 1;
    hud_render(&h, image);
    assert(memcmp(image + 264 * HUD_WIDTH, other + 264 * HUD_WIDTH, 40 * HUD_WIDTH * 4));
    uint32_t frame = 0xff000000u, half = 0x80ff0000u;
    hud_blend(&frame, &half, 1, 0);
    assert(frame == 0xff800000u);
    frame = 0xff000000u;
    hud_blend(&frame, &half, 1, 1);
    assert(frame == 0xff000080u);
    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");
        h.confirm = 0;
        h.selected = 0;
        hud_render(&h, image);
        fprintf(f, "P6 %d %d 255\n", HUD_WIDTH, HUD_HEIGHT);
        for (int i = 0; i < HUD_WIDTH * HUD_HEIGHT; i++) {
            uint32_t back = 0xff304838u;
            hud_blend(&back, image + i, 1, 0);
            uint8_t rgb[3] = {(uint8_t)(back >> 16), (uint8_t)(back >> 8), (uint8_t)back};
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
    }

    arena = mmap(NULL, ARENA + GAME_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(arena != MAP_FAILED);
    arena = (uint8_t *)(((uintptr_t)arena + GAME_PAGE - 1) & ~(uintptr_t)(GAME_PAGE - 1)); /* modules start on a page */
    record.mapbase = (uintptr_t)arena;
    record.mapsize = DRIVER_AT;
    record.next = (uintptr_t)&driver;
    driver.mapbase = (uintptr_t)arena + DRIVER_AT;
    driver.mapsize = 0x4000;
    record.eh_frame = (uintptr_t)arena + EH_AT;
    record.eh_frame_size = EH_SIZE;
    head = (uintptr_t)&record;
    flip_import = (uint64_t *)(arena + DATA_AT + 0x100);
    register_import = (uint64_t *)(arena + DATA_AT + 0x108);
    *flip_import = (uintptr_t)real_flip;
    *register_import = (uintptr_t)real_register;

    steps(0, 2);
    assert(*flip_import == (uintptr_t)real_flip); /* off: untouched */
    steps(1, 3);
    assert(*flip_import != (uintptr_t)real_flip && *register_import != (uintptr_t)real_register);

    uint32_t *fb = (uint32_t *)(arena + FB_AT);
    size_t one = 1280 * 720 * 4, gap = 4u << 20; /* a tiled 1280 x 720 buffer takes 10 x 6 tiles */
    struct { uint64_t data, metadata, reserved[2]; } buffers[2] = {{(uintptr_t)fb, 0, {0, 0}},
                                                                     {(uintptr_t)fb + gap, 0, {0, 0}}};
    struct attribute a = {.tiling = 0, .width = 1280, .height = 720, .format = FORMAT_BGRA};
    struct hud shown_model = h;
    video_show(&shown_model);
    pthread_t t;
    for (uint32_t tiling = 0; tiling <= 1; tiling++) {
        a.tiling = tiling;
        assert(((register_fn)*register_import)(3, 0, 0, buffers, 2, &a, 5, (void *)0x1234) == 9);
        memset(fb, 0x40, gap * 2);
        atomic_store(&game_stop, 0);
        pthread_create(&t, NULL, game, NULL);
        int64_t until = now_us() + 600000;
        while (now_us() < until) steps(1, 1);
        atomic_store(&game_stop, 1);
        pthread_join(t, NULL);
        size_t touched = 0, first = 0;
        for (size_t i = 0; i < gap / 4; i++) first += fb[i] != 0x40404040u;
        for (size_t i = 0; i < gap / 4; i++) touched += fb[gap / 4 + i] != 0x40404040u;
        assert(!first && touched > 1000 && video_can_draw()); /* buffer 1, the one flipped */
        size_t y = 720 - HUD_HEIGHT - 48, x = (1280 - HUD_WIDTH) / 2 + 95;
        y += 75;
        size_t at = tiling == TILING_TILED ? ((y / 128) * 10 + x / 128) * 16384 + hud_tile_offset(x % 128, y % 128) / 4 : y * 1280 + x;
        assert(fb[gap / 4 + at] == (0x40000000u | CYAN));
        if (tiling == TILING_TILED) /* tiles the menu does not reach are not written: the first tile row */
            for (size_t i = 0; i < 10 * 16384; i++) assert(fb[gap / 4 + i] == 0x40404040u);
    }
    assert(fb[0] == 0x40404040u && !outside);

    a.width = 3840;
    a.height = 2160; /* larger than the memory there is */
    assert(((register_fn)*register_import)(3, 0, 0, buffers, 2, &a, 5, (void *)0x1234) == 9);
    atomic_store(&game_stop, 0);
    pthread_create(&t, NULL, game, NULL);
    int64_t until = now_us() + 600000;
    while (now_us() < until) steps(1, 1);
    atomic_store(&game_stop, 1);
    pthread_join(t, NULL);
    assert(!outside && v.off);

    struct box *b = (struct box *)(v.cave + BOX_AT);
    b->want = 3; /* a payload that dies: the waiting runs out */
    for (int i = 0; i < 3; i++) {
        int64_t from = now_us();
        assert(((flip_fn)*flip_import)(3, 0, 1, 0) == 7);
        assert(now_us() - from < 200000);
    }
    assert(!b->want);

    steps(0, 1);
    assert(*flip_import == (uintptr_t)real_flip && *register_import == (uintptr_t)real_register);

    /* A PS4-style game that flips from its command buffers: no SubmitFlip anywhere; its
     * registration is imported by a library. Nothing is drawn; a copy is kept. */
    *flip_import = (uintptr_t)real_gnm;
    *register_import = 0;
    uint64_t *library_import = (uint64_t *)(arena + DRIVER_AT + 0x40);
    *library_import = (uintptr_t)real_register1;
    snprintf(folder, sizeof folder, "/tmp/hud-sim-%d", (int)getpid());
    assert(!mkdir(folder, 0700));
    video_show(NULL);
    steps(1, 3);
    assert(*library_import != (uintptr_t)real_register1);
    void *addresses[2] = {fb, (uint8_t *)fb + one};
    uint32_t old_attribute[10] = {0x80000000u, 0, 0, 1280, 720, 1280, 0, 0, 0, 0};
    assert(((int (*)(int, int, void *const *, int, const void *))*library_import)(3, 0, addresses, 2, old_attribute) == 11);
    assert(old_registered == 1);
    for (size_t i = 0; i < one / 4; i++) fb[i] = (uint32_t)i;
    char path[700];
    snprintf(path, sizeof path, "%s/frame.bin", folder);
    steps(1, 3);
    assert(access(path, F_OK)); /* only when the menu is asked for */
    video_show(&shown_model);
    steps(1, 3);
    assert(!video_can_draw());
    FILE *copy = fopen(path, "rb");
    assert(copy);
    static uint32_t back[1280 * 720];
    assert(fread(back, 1, sizeof back, copy) == sizeof back && !memcmp(back, fb, sizeof back));
    fclose(copy);
    for (size_t i = 0; i < one / 4; i++) assert(fb[i] == (uint32_t)i); /* read, not written */
    unlink(path);
    snprintf(path, sizeof path, "%s/frame.txt", folder);
    assert(!access(path, F_OK));
    unlink(path);
    rmdir(folder);
    steps(0, 1);
    assert(*library_import == (uintptr_t)real_register1);
    *flip_import = (uintptr_t)real_flip;
    *register_import = (uintptr_t)real_register;
    steps(1, 3);
    alive = 0;
    steps(1, 2);
    remove_hooks();
    assert(!writes_after_exit);
    puts("all checks passed");
    return 0;
}

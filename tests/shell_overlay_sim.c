/* Host simulator for tools/shell_overlay/overlay_blob.c against a pretend Mono that keeps
 * the widget tree, so that places and sizes can be checked.
 *   shell_overlay_sim unit ASSETS [DUMP]  parsing, input, layout of every state, with the
 *                                         pictures hud_gfx.c writes into ASSETS
 *   shell_overlay_sim live PORT           the whole blob against a running daemon: the six
 *                                         tiles, as real HTTP requests */
#include "../tools/shell_overlay/hud_gfx.h"
#include "../tools/shell_overlay/overlay.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ---------- pretend Mono ---------- */
struct obj {
    char name[96];
    struct obj *type, *parent, *image, *kids[1024];
    uint32_t argc;
    int kid_count, hidden;
    float x, y, w, h;
    int px, py; /* ImageAsset: the picture's own size */
};

static const char *asset_dir; /* NULL: pictures are not looked at */
static struct obj *scene_root;

static struct obj *mk(const char *name, struct obj *type, uint32_t argc) {
    struct obj *o = calloc(1, sizeof *o);
    snprintf(o->name, sizeof o->name, "%s", name);
    o->type = type;
    o->argc = argc;
    return o;
}

static void *get_root_domain(void) { static struct obj d; return &d; }
static void *thread_attach(void *d) { (void)d; return mk("thread", 0, 0); }
static void thread_detach(void *t) { (void)t; }
static void *image_loaded(const char *n) { return mk(n, 0, 0); }
static void *assembly_open(void *d, const char *f) { (void)d; return mk(f, 0, 0); }
static void *assembly_get_image(void *a) { return a; }
static void *class_from_name(void *i, const char *ns, const char *n) { (void)i; (void)ns; return mk(n, 0, 0); }
static void *class_get_parent(void *c) {
    struct obj *o = c;
    return (!strcmp(o->name, "Panel") || !strcmp(o->name, "ImageBox")) ? mk("Widget", 0, 0) : NULL;
}
static const char *class_get_name(void *c) { return ((struct obj *)c)->name; }
static void *class_get_methods(void *c, void **iter) {
    struct obj *o = c;
    uintptr_t idx = (uintptr_t)*iter;
    if (!strcmp(o->name, "Widget") && idx == 0) { *iter = (void *)1; return mk("RemoveFromParent", o, 0); }
    if (!strcmp(o->name, "Application") && idx == 0) { *iter = (void *)1; return mk("Update", o, 1); }
    return NULL;
}
static const char *method_get_name(void *m) { return ((struct obj *)m)->name; }
static void *method_signature(void *m) { return m; }
static uint32_t signature_get_param_count(void *sig) { return ((struct obj *)sig)->argc; }
static void *method_from_name(void *c, const char *n, int argc) { return mk(n, c, (uint32_t)(argc > 0 ? argc : 0)); }
static void *property_from_name(void *c, const char *n) { return mk(n, c, 1); }
static void *set_method(void *p) { return p; }
static uint8_t fake_update_code[16] = {0x55, 0x48, 0x89, 0xe5};
static void *compile_method(void *m) { (void)m; return fake_update_code; }

/* A picture the blob asks for must be one the generator writes. */
static void load_picture(struct obj *asset, const char *path) {
    static const char prefix[] = "/user/data/ps5-stream/";
    assert(!strncmp(path, prefix, sizeof prefix - 1));
    snprintf(asset->name, sizeof asset->name, "%s", path + sizeof prefix - 1);
    if (!asset_dir) return;
    char file[600];
    uint8_t head[24];
    snprintf(file, sizeof file, "%s/%s", asset_dir, asset->name);
    FILE *f = fopen(file, "rb");
    if (!f) { fprintf(stderr, "no picture %s\n", file); exit(1); }
    assert(fread(head, 1, sizeof head, f) == sizeof head);
    fclose(f);
    asset->px = head[18] << 8 | head[19];
    asset->py = head[22] << 8 | head[23];
}

static void *runtime_invoke(void *method, void *object, void **argv, void **exc) {
    (void)exc;
    struct obj *m = method, *o = object;
    const char *n = m->name;
    if (!strcmp(n, "FindContainerSceneByPath")) return mk("GameScene", 0, 0);
    if (!strcmp(n, "get_RootWidget")) return scene_root;
    if (!strcmp(n, "RemoveFromParent")) {
        struct obj *p = o->parent;
        for (int i = 0; p && i < p->kid_count; i++)
            if (p->kids[i] == o) { memmove(p->kids + i, p->kids + i + 1, sizeof *p->kids * (size_t)(p->kid_count - i - 1)); p->kid_count--; break; }
        o->parent = NULL;
        return NULL;
    }
    if (!argv) return NULL; /* a getter or an empty constructor */
    if (!strcmp(n, "AppendChild")) {
        assert(o->kid_count < 1024);
        o->kids[o->kid_count++] = argv[0];
        ((struct obj *)argv[0])->parent = o;
    } else if (!strcmp(n, ".ctor") && !strcmp(o->name, "ImageAsset")) {
        load_picture(o, ((struct obj *)argv[0])->name);
    } else if (!strcmp(n, "X")) o->x = *(float *)argv[0];
    else if (!strcmp(n, "Y")) o->y = *(float *)argv[0];
    else if (!strcmp(n, "Width")) o->w = *(float *)argv[0];
    else if (!strcmp(n, "Height")) o->h = *(float *)argv[0];
    else if (!strcmp(n, "Visible")) o->hidden = !*(uint8_t *)argv[0];
    else if (!strcmp(n, "Image")) o->image = argv[0];
    return NULL;
}
static void *object_new(void *d, void *c) { (void)d; return mk(((struct obj *)c)->name, c, 0); }
static void *object_unbox(void *o) { return o; }
static void *object_get_class(void *o) { return ((struct obj *)o)->type; }
static void *string_new(void *d, const char *s) { (void)d; return mk(s, 0, 0); }
#define GC_MAX 200000
static void *gc_table[GC_MAX];
static uint32_t gc_next = 1;
static int gc_live;
static uint32_t gchandle_new(void *o, int p) {
    (void)p;
    assert(gc_next < GC_MAX);
    gc_table[gc_next] = o;
    gc_live++;
    return gc_next++;
}
static void *gchandle_get_target(uint32_t h) { return h < GC_MAX ? gc_table[h] : NULL; }
static void gchandle_free(uint32_t h) {
    assert(h > 0 && h < GC_MAX && gc_table[h]);
    gc_table[h] = NULL;
    gc_live--;
}

static struct overlay_args a;

static void set_mono(void) {
    scene_root = mk("RootWidget", 0, 0);
    a.mono_get_root_domain = get_root_domain;
    a.mono_thread_attach = thread_attach;
    a.mono_thread_detach = thread_detach;
    a.mono_image_loaded = image_loaded;
    a.mono_domain_assembly_open = assembly_open;
    a.mono_assembly_get_image = assembly_get_image;
    a.mono_class_from_name = class_from_name;
    a.mono_class_get_parent = class_get_parent;
    a.mono_class_get_name = class_get_name;
    a.mono_class_get_methods = class_get_methods;
    a.mono_method_get_name = method_get_name;
    a.mono_method_signature = method_signature;
    a.mono_signature_get_param_count = signature_get_param_count;
    a.mono_class_get_method_from_name = method_from_name;
    a.mono_class_get_property_from_name = property_from_name;
    a.mono_property_get_get_method = set_method;
    a.mono_property_get_set_method = set_method;
    a.mono_compile_method = compile_method;
    a.mono_runtime_invoke = runtime_invoke;
    a.mono_object_new = object_new;
    a.mono_object_unbox = object_unbox;
    a.mono_object_get_class = object_get_class;
    a.mono_string_new = string_new;
    a.mono_gchandle_new = gchandle_new;
    a.mono_gchandle_get_target = gchandle_get_target;
    a.mono_gchandle_free = gchandle_free;
}

/* ---------- what is on the screen ---------- */
/* The text of a run as read from its glyph boxes; also its left and right edges. */
static const char *run_read(int id, int *left, int *right) {
    static char text[OV_RUN_MAX + 1];
    const struct ov_run *r = &a.ui.runs[id];
    int n = 0, last = 0, l = 1 << 20, rt = 0;
    for (int i = 0; i < r->made; i++) {
        const struct obj *box = gc_table[r->box[i]];
        if (!r->glyph[i]) { text[i] = ' '; continue; }
        assert(!box->hidden && box->image);
        if ((int)box->y != r->top) { /* all on one line */
            fprintf(stderr, "run %d: glyph %d at y %.0f, the line is at %d\n", id, i, box->y, r->top);
            exit(1);
        }
        if (asset_dir) assert((int)box->w == box->image->px && (int)box->h == box->image->py); /* never scaled */
        text[i] = r->glyph[i] - 1 < 95 ? (char)(r->glyph[i] - 1 + 32) : '^';
        last = i + 1;
        if ((int)box->x + HUD_GLYPH_PAD < l) l = (int)box->x + HUD_GLYPH_PAD;
        if ((int)(box->x + box->w) - HUD_GLYPH_PAD > rt) rt = (int)(box->x + box->w) - HUD_GLYPH_PAD;
    }
    n = last;
    text[n] = 0;
    if (left) *left = l;
    if (right) *right = rt;
    return text;
}

/* The run says exactly this (nothing cut off) and stays between lo and hi. */
static void shows(int id, const char *expected, int lo, int hi) {
    int l, r;
    const char *text = run_read(id, &l, &r);
    if (strcmp(text, expected) || (*expected && (l < lo || r > hi))) {
        fprintf(stderr, "run %d: \"%s\" at %d..%d, wanted \"%s\" inside %d..%d\n", id, text, l, r, expected, lo, hi);
        exit(1);
    }
}

/* Pictures that are not glyphs keep their own size. */
static void check_sizes(const struct obj *o) {
    if (o->hidden) return;
    if (o->image && asset_dir && ((int)o->w != o->image->px || (int)o->h != o->image->py)) {
        fprintf(stderr, "%s is %dx%d, shown as %.0fx%.0f\n", o->image->name, o->image->px, o->image->py, o->w, o->h);
        exit(1);
    }
    for (int i = 0; i < o->kid_count; i++) check_sizes(o->kids[i]);
}

static void dump_tree(FILE *f, const struct obj *o) {
    if (o->hidden) return;
    if (o->image) fprintf(f, "%.0f %.0f %s\n", o->x, o->y, o->image->name);
    for (int i = 0; i < o->kid_count; i++) dump_tree(f, o->kids[i]);
}

static FILE *dump;
static void snapshot(const char *name) {
    check_sizes(scene_root);
    if (!dump) return;
    fprintf(dump, "# %s\n", name);
    dump_tree(dump, scene_root);
}

static const struct obj *widget(uint32_t h) { return gc_table[h]; }
static const char *picture(uint32_t h) { return widget(h)->image->name; }

/* ---------- unit mode ---------- */
static int64_t fake_now_ms = 1000;
static int fake_clock(int clk, struct ov_timespec *ts) {
    (void)clk;
    ts->tv_sec = fake_now_ms / 1000;
    ts->tv_nsec = (fake_now_ms % 1000) * 1000000;
    return 0;
}
static int no_sleep(unsigned us) { (void)us; return 0; }

#define SAMPLE(state, seq) \
    "{\"state\":\"" state "\",\"elapsed_sec\":1457,\"resolution_fps\":\"1080p60\",\"bitrate_mbps\":17.3," \
    "\"drops\":0,\"visibility\":\"private\",\"watch_url\":\"https://youtu.be/EXAMPLE-ID1\",\"vp9_active\":true," \
    "\"opus_active\":true,\"hotkey_mask\":1051648,\"error\":\"\",\"output\":\"dash\",\"format\":\"VP9 1080p60\"," \
    "\"hotkey\":\"touchpad\",\"hotkey_label\":\"L1+R1+Touchpad\",\"panel\":\"http://203.0.113.7:8083/overlay\"," \
    "\"fps\":59.9,\"queued\":1,\"queue\":6,\"backlog\":3,\"audio_backlog\":1,\"toggle_seq\":" #seq "}"

static void tick(int64_t now) {
    fake_now_ms = now;
    a.ui.last_paint_ms = 0;
    overlay_ui_tick(&a);
}
static void press(uint32_t button, int64_t now) {
    overlay_input_step(&a, button, now);
    overlay_input_step(&a, 0, now + 20);
}

static void check_main_view(const char *status, const char *go1, const char *go2, const char *pause1, const char *pause2) {
    shows(OV_T_STATUS, status, STATUS_X, TOP_DIV2 - 4);
    shows(OV_T_FORMAT, "VP9 1080p60", TOP_DIV2 + 4, TOP_X + TOP_W - 10);
    shows(OV_T_TIMER, "00:24:17", TIMER_TEXT_X, DECK_RIGHT - 8);
    shows(OV_T_RATE, "17.3 Mbps", RATE_X, BAR_DIV2 - 6);
    shows(OV_T_DROPS, "0 Drops", RATE_X, BAR_DIV2 - 6);
    shows(OV_T_HINT, "Hold L1+R1+Touchpad (2s)", HINT_TEXT_X - 1, HINT_X + HINT_W - HINT_PAD + 1);
    const char *titles[OV_TILES] = {go1, pause1, "Private", "Link / QR", "Telemetry", "Quit ELF"};
    for (int i = 0; i < OV_TILES; i++) {
        shows(OV_T_TILE + 2 * i, titles[i], TILE_X(i) + 4, TILE_X(i) + TILE_W - 4);
        shows(OV_T_TILE + 2 * i + 1, i == 0 ? go2 : i == 1 ? pause2 : "", TILE_X(i) + 4, TILE_X(i) + TILE_W - 4);
    }
}

static int unit(const char *assets, const char *dump_path) {
    asset_dir = assets;
    assert(!hud_gfx_generate(assets));
    if (dump_path) assert((dump = fopen(dump_path, "w")));
    set_mono();
    a.usleep = no_sleep;
    a.clock_gettime = fake_clock;

    /* Start: reflection and hook, nothing in the scene */
    a.stop_requested = 1;
    a.shared.open = 1; /* whatever was there before */
    a.shared.ui_unloaded = 1;
    overlay_main(&a);
    assert(!strcmp(a.ui.detach_name, "RemoveFromParent()"));
    assert(a.update_hook.target == (uint64_t)(uintptr_t)fake_update_code);
    assert(!a.shared.open && !a.ui.built && !a.ui.visible);
    a.stop_requested = 0;
    a.shared.unload_requested = a.shared.ui_unloaded = 0;

    /* The first answers of the daemon do not open it, nor does a restarted daemon */
    overlay_parse_hud_json(&a.shared, SAMPLE("LIVE", 3));
    tick(1000);
    overlay_parse_hud_json(&a.shared, SAMPLE("LIVE", 3));
    overlay_parse_hud_json(&a.shared, SAMPLE("LIVE", 0));
    tick(1500);
    assert(!a.shared.open && !a.ui.built && scene_root->kid_count == 0);
    assert(!strcmp(a.shared.state, "LIVE") && a.shared.uptime == 1457 && a.shared.fps_x10 == 599 &&
           a.shared.mbps_x10 == 173 && a.shared.video && a.shared.audio &&
           a.shared.hotkey_mask == OV_BTN_DEFAULT_COMBO &&
           !strcmp(a.shared.watch_url, "https://youtu.be/EXAMPLE-ID1"));
    /* The panel's button does */
    overlay_parse_hud_json(&a.shared, SAMPLE("LIVE", 1));
    tick(1600);
    assert(a.shared.open && a.ui.visible && scene_root->kid_count == 1);
    overlay_parse_hud_json(&a.shared, SAMPLE("LIVE", 2));
    tick(1700);
    assert(!a.shared.open && !a.ui.built && scene_root->kid_count == 0);

    /* Two seconds of the shortcut */
    assert(!overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 2000) && !a.shared.open);
    assert(!overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 3500) && !a.shared.open);
    assert(overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 4100) == 1 && a.shared.open);
    assert(overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 7000) == 1 && a.shared.open);
    assert(overlay_input_step(&a, 0, 7100) == 1 && a.shared.open);
    tick(7100);
    assert(a.ui.built && a.ui.visible);
    check_main_view("LIVE", "Stop", "Stream", "Pause", "Stream");
    assert(!strcmp(picture(a.ui.status_dot), "hud_dot_green.png"));
    assert(!strcmp(picture(a.ui.vp9_dot), "hud_dot_green.png"));
    assert(!strcmp(picture(a.ui.output_image), "hud_yt_dash.png"));
    assert(!strcmp(picture(a.ui.tile_bg[0]), "hud_card_sel.png"));
    /* the dots stand clear of their words, the timer ends where the deck does */
    assert(widget(a.ui.vp9_dot)->x - (VIDEO_TEXT_X + HUD_W_VP9_RING) >= 10);
    assert(widget(a.ui.opus_dot)->x - (AUDIO_TEXT_X + HUD_W_OPUS) >= 10);
    assert(VIDEO_DOT_X + DOT_SIZE < BAR_DIV3 && AUDIO_DOT_X + DOT_SIZE < DECK_RIGHT - 16);
    assert(YT_TEXT_X + HUD_W_YOUTUBE + HUD_W_DASH + 4 < BAR_DIV1);
    assert(TIMER_X + TIMER_W == DECK_RIGHT && HINT_X > DECK_X && HINT_X + HINT_W < DECK_RIGHT);
    assert(HUD_W_HOLD_LONGEST + 2 * HINT_PAD < HINT_W);
    snapshot("live");

    /* Stop needs a second press within three seconds */
    press(OV_BTN_CROSS, 7200);
    assert(a.shared.confirm_tile == OV_TILE_GO && a.shared.pending_action == OV_ACT_NONE);
    tick(7300);
    shows(OV_T_BANNER, "Press X again to confirm: Stop Stream (3s)    O Cancel", DECK_X + 20, DECK_RIGHT - 20);
    assert(!widget(a.ui.banner_layer)->hidden && !strcmp(picture(a.ui.tile_bg[0]), "hud_card_conf.png"));
    snapshot("confirm");
    overlay_input_step(&a, 0, 10500);
    assert(a.shared.confirm_tile == -1);
    press(OV_BTN_CROSS, 10600);
    press(OV_BTN_CROSS, 10800);
    assert(a.shared.pending_action == OV_ACT_STOP);
    a.shared.pending_action = OV_ACT_NONE;
    a.shared.note[0] = 0;

    /* Every state, and the longer words */
    static const char *const OTHER[][2] = {{"READY", SAMPLE("READY", 2)}, {"PAUSED", SAMPLE("PAUSED", 2)},
                                           {"WAIT", SAMPLE("WAIT", 2)}, {"ERROR", SAMPLE("ERROR", 2)}};
    for (int i = 0; i < 4; i++) {
        overlay_parse_hud_json(&a.shared, OTHER[i][1]);
        tick(11000);
        int paused = i == 1, active = i == 1 || i == 2;
        check_main_view(OTHER[i][0], active ? "Stop" : "Go Live", active ? "Stream" : "",
                        paused ? "Resume" : "Pause", paused ? "" : "Stream");
        snapshot(OTHER[i][0]);
    }
    a.shared.daemon_online = 0;
    tick(11000);
    shows(OV_T_STATUS, "OFFLINE", STATUS_X, TOP_DIV2 - 4);

    /* Visibility: private -> unlisted -> public -> private */
    overlay_parse_hud_json(&a.shared, SAMPLE("READY", 2));
    press(OV_BTN_RIGHT, 11100);
    press(OV_BTN_RIGHT, 11200);
    assert(a.shared.selected == OV_TILE_VISIBILITY);
    static const char *const NEXT[3] = {"unlisted", "public", "private"};
    static const char *const SHOWN[3] = {"Unlisted", "Public", "Private"};
    for (int i = 0; i < 3; i++) {
        press(OV_BTN_CROSS, 11300 + i * 100);
        assert(!strcmp(a.shared.privacy, NEXT[i]) && a.shared.pending_action == OV_ACT_PRIVACY);
        a.shared.pending_action = OV_ACT_NONE;
        tick(11350 + i * 100);
        shows(OV_T_TILE + 4, SHOWN[i], TILE_X(2), TILE_X(2) + TILE_W);
    }

    /* Link / QR and Telemetry; O goes back, not out */
    press(OV_BTN_RIGHT, 11700);
    press(OV_BTN_CROSS, 11800);
    assert(a.shared.subpanel == OV_SUB_LINK);
    tick(11850);
    assert(!widget(a.ui.sub_layer)->hidden);
    shows(OV_T_SUB_TITLE, "Link / QR", SUB_TEXT_X, DECK_RIGHT);
    shows(OV_T_SUB_LINE, "YouTube:  https://youtu.be/EXAMPLE-ID1", SUB_TEXT_X, DECK_RIGHT - 20);
    shows(OV_T_SUB_LINE + 1, "Web panel:  http://203.0.113.7:8083/overlay", SUB_TEXT_X, DECK_RIGHT - 20);
    snapshot("link");
    press(OV_BTN_CIRCLE, 11900);
    assert(a.shared.subpanel == OV_SUB_NONE && a.shared.open);
    press(OV_BTN_RIGHT, 12000);
    press(OV_BTN_CROSS, 12100);
    assert(a.shared.subpanel == OV_SUB_TELEMETRY);
    tick(12150);
    shows(OV_T_SUB_LINE, "State:  READY    Bitrate:  17.3 Mbps    Capture:  59.9 fps", SUB_TEXT_X, DECK_RIGHT - 20);
    shows(OV_T_SUB_LINE + 2, "DASH queue:  1 / 6    Drops:  0", SUB_TEXT_X, DECK_RIGHT - 20);
    shows(OV_T_SUB_LINE + 3, "Last error:  none", SUB_TEXT_X, DECK_RIGHT - 20);
    snapshot("telemetry");
    snprintf(a.shared.error, sizeof a.shared.error,
             "the server answered 500 to a segment upload and then closed the connection before the retry");
    a.shared.seq++;
    tick(12200);
    shows(OV_T_SUB_LINE + 3, "Last error:  the server answered 500 to a segment upload and then closed", SUB_TEXT_X, DECK_RIGHT - 20);
    shows(OV_T_SUB_LINE + 4, "the connection before the retry", SUB_TEXT_X, DECK_RIGHT - 20);
    press(OV_BTN_CIRCLE, 12300);
    assert(a.shared.subpanel == OV_SUB_NONE && a.shared.open);
    tick(12350);
    assert(widget(a.ui.sub_layer)->hidden);

    /* Text too long for its place ends in dots, inside it; other shortcuts are drawn */
    snprintf(a.shared.format, sizeof a.shared.format, "RTMP 2160p60 and more of it");
    snprintf(a.shared.hotkey_label, sizeof a.shared.hotkey_label, "L1+R1+\xe2\x97\x80");
    a.shared.seq++;
    tick(12400);
    int l, r;
    assert(strstr(run_read(OV_T_FORMAT, &l, &r), "..") && r <= TOP_X + TOP_W - 10);
    shows(OV_T_HINT, "Hold L1+R1+^ (2s)", HINT_TEXT_X, HINT_X + HINT_W - HINT_PAD);

    /* Twenty idle seconds close it; every widget handle is freed, pictures are kept */
    tick(40000);
    assert(!a.shared.open && !a.ui.visible && !a.ui.built && scene_root->kid_count == 0);
    int kept = gc_live;
    /* open and close again: nothing accumulates */
    a.shared.open = 1;
    a.shared.last_input_ms = 0;
    a.shared.seq++;
    tick(41000);
    a.shared.open = 0;
    a.shared.seq++;
    tick(41100);
    assert(gc_live == kept);

    /* Quit: the tile only queues it; the network thread unloads */
    a.shared.open = 1;
    a.shared.selected = OV_TILE_QUIT;
    a.shared.last_input_ms = 42000;
    a.shared.seq++;
    tick(42000);
    press(OV_BTN_CROSS, 42100);
    press(OV_BTN_CROSS, 42300);
    assert(a.shared.pending_action == OV_ACT_QUIT && !a.shared.open && !a.shared.unload_requested);

    a.shared.unload_requested = 1;
    tick(43000);
    assert(a.shared.ui_unloaded && gc_live == 0 && scene_root->kid_count == 0);
    if (dump) fclose(dump);
    puts("all checks passed");
    return 0;
}

/* ---------- live mode ---------- */
static atomic_uint pad_buttons;
static atomic_int quit_sent, intercepted;
static char sent[64 * 1024];
static size_t sent_len;
static pthread_mutex_t sent_mutex = PTHREAD_MUTEX_INITIALIZER;

static int real_clock(int clk, struct ov_timespec *ts) {
    (void)clk;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    ts->tv_sec = t.tv_sec;
    ts->tv_nsec = t.tv_nsec;
    return 0;
}
static int real_sleep(unsigned us) { return usleep(us); }
static int sock_open(int d, int t, int p) { (void)d; (void)t; (void)p; return socket(AF_INET, SOCK_STREAM, 0); }
static int sock_connect(int fd, const void *address, uint32_t n) {
    const struct ov_sockaddr_in *in = address; /* FreeBSD's layout */
    (void)n;
    struct sockaddr_in own = {0};
    own.sin_family = AF_INET;
    own.sin_port = in->sin_port;
    own.sin_addr.s_addr = in->sin_addr;
    return connect(fd, (struct sockaddr *)&own, sizeof own);
}
static int64_t sock_send(int fd, const void *data, size_t n, int flags) {
    if (n > 5 && !memcmp(data, "POST ", 5)) {
        pthread_mutex_lock(&sent_mutex);
        if (sent_len + n < sizeof sent) { memcpy(sent + sent_len, data, n); sent_len += n; }
        pthread_mutex_unlock(&sent_mutex);
        if (!memcmp(data, "POST /api/quit ", 15)) {
            /* by now the HUD is out of the scene and the controller is the game's again */
            assert(a.shared.ui_unloaded && !a.ui.built && scene_root->kid_count == 0 && !atomic_load(&intercepted));
            atomic_store(&quit_sent, 1);
        }
    }
    return send(fd, data, n, flags | MSG_NOSIGNAL);
}
static int64_t sock_recv(int fd, void *data, size_t n, int flags) { return recv(fd, data, n, flags); }
static int sock_close(int fd) { return close(fd); }
static int pad_get_handle(int u, int t, int i) { (void)u; (void)t; (void)i; return 3; }
static int pad_read_state(int h, void *data) {
    (void)h;
    uint32_t b = atomic_load(&pad_buttons);
    memcpy(data, &b, sizeof b);
    return 0;
}
static int pad_set_intercept(int on) { atomic_store(&intercepted, on); return 0; }

static void run_ui(int ms) {
    for (int i = 0; i < ms / 10; i++) {
        overlay_ui_tick(&a);
        usleep(10000);
    }
}
#define WAIT(condition, seconds)                                                        \
    do {                                                                                \
        int left_ = (seconds) * 100;                                                    \
        while (!(condition) && left_--) run_ui(10);                                     \
        if (!(condition)) {                                                             \
            fprintf(stderr, "line %d: %s [state %s, note %s]\n", __LINE__, #condition, \
                    a.shared.state, a.shared.note);                                     \
            exit(1);                                                                    \
        }                                                                               \
    } while (0)

static void tap(uint32_t button) {
    atomic_store(&pad_buttons, button);
    run_ui(100);
    atomic_store(&pad_buttons, 0);
    run_ui(100);
}
static void open_menu(void) {
    if (a.shared.open) return;
    atomic_store(&pad_buttons, OV_BTN_DEFAULT_COMBO);
    run_ui(2400);
    atomic_store(&pad_buttons, 0);
    run_ui(200);
    assert(a.shared.open && a.ui.visible);
}
static void select_tile(int tile) {
    open_menu();
    for (int i = 0; i < OV_TILES && a.shared.selected != tile; i++) tap(OV_BTN_RIGHT);
    assert(a.shared.selected == tile);
}
static int count_sent(const char *text) {
    int n = 0;
    pthread_mutex_lock(&sent_mutex);
    sent[sent_len] = 0;
    for (const char *p = sent; (p = strstr(p, text)); p++) n++;
    pthread_mutex_unlock(&sent_mutex);
    return n;
}
static void *blob_thread(void *unused) {
    (void)unused;
    overlay_main(&a);
    return NULL;
}
static const char *tile_text(int tile) { return run_read(OV_T_TILE + 2 * tile, NULL, NULL); }

static int live(int port) {
    set_mono();
    a.usleep = real_sleep;
    a.clock_gettime = real_clock;
    a.sock_open = sock_open;
    a.sock_connect = sock_connect;
    a.sock_send = sock_send;
    a.sock_recv = sock_recv;
    a.sock_close = sock_close;
    a.pad_get_handle = pad_get_handle;
    a.pad_read_state = pad_read_state;
    a.pad_set_intercept = pad_set_intercept;
    a.pad_user_id = 1;
    a.pad_handle = -1;
    a.port = (uint16_t)port;
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, blob_thread, NULL));

    WAIT(a.stage == OV_STAGE_HOOKED && a.shared.daemon_online, 5);
    run_ui(3000);
    assert(!a.shared.open && !a.ui.built && scene_root->kid_count == 0 && !atomic_load(&intercepted));

    /* POST /api/menu/toggle from the panel opens it */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    static const char ask[] = "POST /api/menu/toggle HTTP/1.1\r\nHost: 127.0.0.1\r\nX-PS5Stream: 1\r\n"
                              "Content-Length: 0\r\n\r\n";
    assert(!connect(fd, (struct sockaddr *)&to, sizeof to) && send(fd, ask, sizeof ask - 1, 0) > 0);
    char answer[256] = "";
    assert(recv(fd, answer, sizeof answer - 1, 0) > 0 && strstr(answer, " 200 "));
    close(fd);
    WAIT(a.shared.open && a.ui.visible, 5);
    WAIT(atomic_load(&intercepted), 1);
    tap(OV_BTN_CIRCLE);
    WAIT(!a.shared.open && !a.ui.built, 2);

    /* 3: Visibility, saved by the daemon and read back */
    select_tile(OV_TILE_VISIBILITY);
    static const char *const NEXT[3] = {"unlisted", "public", "private"};
    static const char *const SHOWN[3] = {"Unlisted", "Public", "Private"};
    for (int i = 0; i < 3; i++) {
        char body[40];
        snprintf(body, sizeof body, "{\"privacy\":\"%s\"}", NEXT[i]);
        tap(OV_BTN_CROSS);
        run_ui(800);
        assert(count_sent(body) == 1 && !strcmp(a.shared.privacy, NEXT[i]) && !strcmp(tile_text(2), SHOWN[i]));
    }

    /* 4 and 5: the subpanels, with what the daemon says */
    select_tile(OV_TILE_LINK);
    tap(OV_BTN_CROSS);
    assert(a.shared.subpanel == OV_SUB_LINK);
    assert(!strcmp(run_read(OV_T_SUB_LINE, NULL, NULL), "YouTube:  no active broadcast"));
    assert(strstr(run_read(OV_T_SUB_LINE + 1, NULL, NULL), "Web panel:  "));
    tap(OV_BTN_CIRCLE);
    assert(a.shared.subpanel == OV_SUB_NONE && a.shared.open);
    select_tile(OV_TILE_TELEMETRY);
    tap(OV_BTN_CROSS);
    assert(strstr(run_read(OV_T_SUB_LINE, NULL, NULL), "State:  READY"));
    tap(OV_BTN_CIRCLE);
    assert(a.shared.subpanel == OV_SUB_NONE && a.shared.open);

    /* 1: Go Live */
    select_tile(OV_TILE_GO);
    tap(OV_BTN_CROSS);
    tap(OV_BTN_CROSS);
    WAIT(count_sent("POST /api/stream/start ") == 1, 3);
    WAIT(!strcmp(a.shared.state, "LIVE"), 30);
    open_menu();
    run_ui(600);
    assert(!strcmp(tile_text(0), "Stop") && !strcmp(run_read(OV_T_STATUS, NULL, NULL), "LIVE"));

    /* 2: Pause and Resume */
    select_tile(OV_TILE_PAUSE);
    tap(OV_BTN_CROSS);
    tap(OV_BTN_CROSS);
    WAIT(!strcmp(a.shared.state, "PAUSED"), 5);
    run_ui(600);
    assert(count_sent("{\"paused\":true}") == 1 && !strcmp(tile_text(1), "Resume"));
    tap(OV_BTN_CROSS);
    tap(OV_BTN_CROSS);
    WAIT(!strcmp(a.shared.state, "LIVE"), 10);
    assert(count_sent("{\"paused\":false}") == 1);

    /* 1: Stop Stream */
    select_tile(OV_TILE_GO);
    tap(OV_BTN_CROSS);
    tap(OV_BTN_CROSS);
    WAIT(count_sent("POST /api/stream/stop ") == 1, 3);
    WAIT(!strcmp(a.shared.state, "READY"), 30);
    run_ui(600);
    open_menu();
    assert(!strcmp(tile_text(0), "Go Live"));

    /* 6: Quit ELF */
    select_tile(OV_TILE_QUIT);
    tap(OV_BTN_CROSS);
    tap(OV_BTN_CROSS);
    WAIT(a.done, 10);
    assert(atomic_load(&quit_sent) && count_sent("POST /api/quit ") == 1);
    pthread_join(thread, NULL);
    puts("all checks passed");
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "unit")) return unit(argv[2], argc > 3 ? argv[3] : NULL);
    if (argc == 3 && !strcmp(argv[1], "live")) return live(atoi(argv[2]));
    return 2;
}

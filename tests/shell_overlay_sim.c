/* Host simulator for tools/shell_overlay/overlay_blob.c: tests Mono reflection
 * (RemoveFromParent & PUI.Application.Update), HUD JSON parsing, gamepad state machine
 * (2s hold, 6 tiles, 2-step 3s confirmation, Visibility, Link/QR, Telemetry, 20s idle,
 * button masking), and clean UI widget creation/update/unload. */
#include "../tools/shell_overlay/overlay.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct obj {
    char name[64];
    struct obj *type;
    uint32_t argc;
};

static struct obj *mk(const char *name, struct obj *type, uint32_t argc) {
    struct obj *o = calloc(1, sizeof *o);
    snprintf(o->name, sizeof o->name, "%s", name);
    o->type = type;
    o->argc = argc;
    return o;
}

static int remove_from_parent_called;
static int gchandle_freed;
static int visible_calls;
static int append_calls;
static uint8_t fake_update_code[16] = {0x55, 0x48, 0x89, 0xe5};

static void *get_root_domain(void) { return mk("domain", 0, 0); }
static void *thread_attach(void *d) { (void)d; return mk("thread", 0, 0); }
static void thread_detach(void *t) { (void)t; }
static void *image_loaded(const char *n) { return mk(n, 0, 0); }
static void *assembly_open(void *d, const char *f) { (void)d; return mk(f, 0, 0); }
static void *assembly_get_image(void *a) { return a; }
static void *class_from_name(void *i, const char *ns, const char *n) { (void)i; (void)ns; return mk(n, 0, 0); }
static void *class_get_parent(void *c) {
    struct obj *o = c;
    return (!strcmp(o->name, "Panel") || !strcmp(o->name, "Label")) ? mk("Widget", 0, 0) : NULL;
}
static const char *class_get_name(void *c) { return ((struct obj *)c)->name; }

static void *class_get_methods(void *c, void **iter) {
    struct obj *o = c;
    uintptr_t idx = (uintptr_t)*iter;
    if (!strcmp(o->name, "Widget") && idx == 0) {
        *iter = (void *)1;
        return mk("RemoveFromParent", o, 0);
    }
    if (!strcmp(o->name, "Application") && idx == 0) {
        *iter = (void *)1;
        return mk("Update", o, 1);
    }
    return NULL;
}
static const char *method_get_name(void *m) { return ((struct obj *)m)->name; }
static void *method_signature(void *m) { return m; }
static uint32_t signature_get_param_count(void *sig) { return ((struct obj *)sig)->argc; }
static void *method_from_name(void *c, const char *n, int argc) { return mk(n, c, (uint32_t)(argc > 0 ? argc : 0)); }
static void *property_from_name(void *c, const char *n) { return mk(n, c, 1); }
static void *set_method(void *p) { return p; }
static void *compile_method(void *m) { (void)m; return fake_update_code; }

static void *runtime_invoke(void *method, void *object, void **argv, void **exc) {
    (void)object; (void)argv; (void)exc;
    struct obj *m = method;
    if (!strcmp(m->name, "FindContainerSceneByPath")) return mk("GameScene", 0, 0);
    if (!strcmp(m->name, "get_RootWidget")) return mk("RootWidget", 0, 0);
    if (!strcmp(m->name, "AppendChild")) append_calls++;
    if (!strcmp(m->name, "RemoveFromParent")) remove_from_parent_called++;
    if (!strcmp(m->name, "Visible")) visible_calls++;
    return NULL;
}
static void *object_new(void *d, void *c) { (void)d; return mk(((struct obj *)c)->name, c, 0); }
static void *object_unbox(void *o) { return o; }
static void *object_get_class(void *o) { return ((struct obj *)o)->type; }
static void *string_new(void *d, const char *s) { (void)d; return mk(s, 0, 0); }
static void *gc_table[128];
static uint32_t gc_next = 1;
static uint32_t gchandle_new(void *o, int p) {
    (void)p;
    assert(gc_next < 128);
    gc_table[gc_next] = o;
    return gc_next++;
}
static void *gchandle_get_target(uint32_t h) { return h < 128 ? gc_table[h] : NULL; }
static void gchandle_free(uint32_t h) {
    assert(h > 0 && h < 128 && gc_table[h] != NULL);
    gc_table[h] = NULL;
    gchandle_freed++;
}

static int64_t fake_now_ms = 1000;
static int fake_clock_gettime(int clk, struct ov_timespec *ts) {
    (void)clk;
    ts->tv_sec = fake_now_ms / 1000;
    ts->tv_nsec = (fake_now_ms % 1000) * 1000000;
    return 0;
}
static int fake_usleep(unsigned us) { (void)us; return 0; }

int main(void) {
    struct overlay_args a;
    memset(&a, 0, sizeof a);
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
    a.usleep = fake_usleep;
    a.clock_gettime = fake_clock_gettime;

    /* 1. Test JSON parsing of GET /api/hud/state */
    const char *sample =
        "{\"state\":\"live\",\"output\":\"dash\",\"format\":\"VP9 1080p60\",\"uptime\":1457,"
        "\"width\":1920,\"height\":1080,\"fps\":59.9,\"kbps\":17300,\"dropped\":2,"
        "\"queued\":1,\"queue\":6,\"backlog\":3,\"audio_backlog\":1,\"video\":true,\"audio\":true,"
        "\"privacy\":\"private\",\"hotkey\":\"touchpad\",\"hotkey_mask\":1051648,"
        "\"hotkey_label\":\"L1+R1+Touchpad\",\"broadcast\":\"https://youtu.be/abc123\","
        "\"panel\":\"http://192.168.1.50:8083/overlay\",\"error\":\"\"}";
    overlay_parse_hud_json(&a.shared, sample);
    assert(a.shared.daemon_online == 1);
    assert(!strcmp(a.shared.state, "live"));
    assert(a.shared.uptime == 1457);
    assert(a.shared.fps_x10 == 599);
    assert(a.shared.kbps == 17300);
    assert(a.shared.dropped == 2);
    assert(a.shared.video == 1 && a.shared.audio == 1);
    assert(a.shared.hotkey_mask == OV_BTN_DEFAULT_COMBO);
    assert(!strcmp(a.shared.broadcast, "https://youtu.be/abc123"));

    /* 2. Test reflection + init via overlay_main (with stop_requested=1 so it exits after init) */
    a.stop_requested = 1;
    a.shared.ui_unloaded = 1;
    overlay_main(&a);
    assert(!strcmp(a.ui.detach_name, "RemoveFromParent()"));
    assert(a.update_hook.target == (uint64_t)(uintptr_t)fake_update_code);

    /* Reset unload flags and apply live HUD JSON to exercise live input + UI ticks */
    a.stop_requested = 0;
    a.shared.unload_requested = 0;
    a.shared.ui_unloaded = 0;
    a.shared.confirm_tile = -1;
    overlay_parse_hud_json(&a.shared, sample);

    /* 3. Test 2-second hold shortcut + release latch + button masking */
    int mask = overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 2000);
    assert(!mask && !a.shared.open);
    mask = overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 3500);
    assert(!mask && !a.shared.open);
    mask = overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 4100);
    assert(mask == 1 && a.shared.open == 1);
    /* Still holding combo must NOT re-toggle */
    mask = overlay_input_step(&a, OV_BTN_DEFAULT_COMBO, 7000);
    assert(mask == 1 && a.shared.open == 1);
    /* Release buttons */
    mask = overlay_input_step(&a, 0, 7100);
    assert(mask == 1 && a.shared.open == 1);

    /* 4. UI tick builds widget tree and displays HUD */
    fake_now_ms = 7100;
    overlay_ui_tick(&a);
    assert(a.ui.built == 1 && a.ui.visible == 1 && append_calls > 10);

    /* 5. Tile 0 (Stop Stream) requires 2-step confirmation within 3s */
    overlay_input_step(&a, OV_BTN_CROSS, 7200);
    overlay_input_step(&a, 0, 7250);
    assert(a.shared.confirm_tile == OV_TILE_GO && a.shared.pending_action == OV_ACT_NONE);
    /* Wait >3s: confirmation expires */
    overlay_input_step(&a, 0, 10500);
    assert(a.shared.confirm_tile == -1);
    /* Press twice quickly: triggers OV_ACT_STOP */
    overlay_input_step(&a, OV_BTN_CROSS, 10600);
    overlay_input_step(&a, 0, 10650);
    overlay_input_step(&a, OV_BTN_CROSS, 10800);
    overlay_input_step(&a, 0, 10850);
    assert(a.shared.pending_action == OV_ACT_STOP);
    a.shared.pending_action = OV_ACT_NONE;

    /* 6. Navigate to Tile 2 (Visibility) while idle -> cycles private -> unlisted -> public */
    strcpy(a.shared.state, "idle");
    overlay_input_step(&a, OV_BTN_RIGHT, 11000); overlay_input_step(&a, 0, 11050);
    overlay_input_step(&a, OV_BTN_RIGHT, 11100); overlay_input_step(&a, 0, 11150);
    assert(a.shared.selected == OV_TILE_VISIBILITY);
    overlay_input_step(&a, OV_BTN_CROSS, 11200); overlay_input_step(&a, 0, 11250);
    assert(!strcmp(a.shared.privacy, "unlisted") && a.shared.pending_action == OV_ACT_PRIVACY);
    a.shared.pending_action = OV_ACT_NONE;

    /* 7. Tile 3 (Link / QR) & Tile 4 (Telemetry) subpanels + Circle closes subpanel */
    overlay_input_step(&a, OV_BTN_RIGHT, 11300); overlay_input_step(&a, 0, 11350);
    overlay_input_step(&a, OV_BTN_CROSS, 11400); overlay_input_step(&a, 0, 11450);
    assert(a.shared.subpanel == OV_SUB_LINK);
    fake_now_ms = 11450;
    overlay_ui_tick(&a);
    overlay_input_step(&a, OV_BTN_CIRCLE, 11500); overlay_input_step(&a, 0, 11550);
    assert(a.shared.subpanel == OV_SUB_NONE && a.shared.open == 1);

    overlay_input_step(&a, OV_BTN_RIGHT, 11600); overlay_input_step(&a, 0, 11650);
    overlay_input_step(&a, OV_BTN_CROSS, 11700); overlay_input_step(&a, 0, 11750);
    assert(a.shared.subpanel == OV_SUB_TELEMETRY);
    fake_now_ms = 11750;
    overlay_ui_tick(&a);
    overlay_input_step(&a, OV_BTN_CIRCLE, 11800); overlay_input_step(&a, 0, 11850);
    assert(a.shared.subpanel == OV_SUB_NONE && a.shared.open == 1);

    /* 8. 20-second idle auto-close detaches and frees all GCHandles cleanly */
    fake_now_ms = 32000;
    overlay_ui_tick(&a);
    assert(a.shared.open == 0 && a.ui.visible == 0 && a.ui.built == 0);
    assert(remove_from_parent_called == 1);
    assert(gchandle_freed > 10);

    /* 9. Clean unload handshake */
    a.shared.unload_requested = 1;
    overlay_ui_tick(&a);
    assert(a.shared.ui_unloaded == 1);

    puts("all checks passed");
    return 0;
}

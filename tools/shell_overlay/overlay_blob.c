/* Full in-game ProsperoCast HUD overlay running inside SceShellUI (Mono PUI).
 *
 * Architecture:
 *  - Background thread (overlay_main): discovers Mono PUI.Application.Update and Widget
 *    removal methods via Mono Reflection (mono_class_get_methods), asks the loader to
 *    install trampolines for Application.Update and libScePad in SceShellUI, then polls
 *    prospero-cast.elf on 127.0.0.1:8083 (GET /api/hud/state) and sends async POST actions.
 *  - UI thread hook (hook_update -> overlay_ui_tick): runs exclusively on SceShellUIMain
 *    inside PUI.Application.Update, builds and updates the widget tree matching
 *    dump_work/overlay_mockup.jpg, and cleanly hides/detaches on unload.
 *  - Gamepad hook (hook_pad_state / hook_pad_read -> overlay_input_step): intercepts
 *    SceShellUI controller reads, detects the configurable 2-second hold shortcut,
 *    steers the 6 tiles & subpanels, auto-closes after 20s idle, and masks menu buttons
 *    from SceShellUI while the overlay is open.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "overlay.h"

#ifdef OVERLAY_BLOB
/* Stored in the RWX code page right after .text.entry; patched by the loader before start. */
__attribute__((section(".text.ctx"), used)) static volatile uint64_t g_ctx_args = 0x5043545841524753ULL;
static inline struct overlay_args *ctx_args(void) { return (struct overlay_args *)(uintptr_t)g_ctx_args; }
#else
static struct overlay_args *g_host_args = 0;
static inline struct overlay_args *ctx_args(void) { return g_host_args; }
#endif

/* ---------- freestanding helpers (no libc calls) ---------- */
static void spin_lock(volatile uint32_t *lk) {
    while (__sync_lock_test_and_set(lk, 1)) {
        __asm__ volatile("pause" ::: "memory");
    }
}

static void spin_unlock(volatile uint32_t *lk) { __sync_lock_release(lk); }

static void ov_zero(void *dst, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static void ov_copy(void *dst, const void *src, size_t n) {
    volatile uint8_t *d = (volatile uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static size_t ov_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static int ov_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void ov_strcpy(char *dst, size_t max, const char *src) {
    if (!max) return;
    size_t i = 0;
    if (src) {
        while (src[i] && i + 1 < max) { dst[i] = src[i]; i++; }
    }
    dst[i] = 0;
}

static void ov_strcat(char *dst, size_t max, const char *src) {
    size_t n = ov_strlen(dst);
    if (n + 1 >= max || !src) return;
    ov_strcpy(dst + n, max - n, src);
}

static void ov_cat_u64(char *dst, size_t max, uint64_t v) {
    char tmp[24];
    int k = 0;
    if (!v) tmp[k++] = '0';
    else while (v && k < 23) { tmp[k++] = (char)('0' + (v % 10)); v /= 10; }
    size_t n = ov_strlen(dst);
    while (k > 0 && n + 1 < max) dst[n++] = tmp[--k];
    dst[n] = 0;
}

static void ov_cat_2d(char *dst, size_t max, uint64_t v) {
    char t[3];
    t[0] = (char)('0' + (v / 10) % 10);
    t[1] = (char)('0' + v % 10);
    t[2] = 0;
    ov_strcat(dst, max, t);
}

static void ov_fmt_uptime(char *dst, size_t max, int64_t sec) {
    if (sec < 0) sec = 0;
    uint64_t h = (uint64_t)sec / 3600;
    uint64_t m = ((uint64_t)sec / 60) % 60;
    uint64_t s = (uint64_t)sec % 60;
    dst[0] = 0;
    if (h < 10) ov_cat_2d(dst, max, h);
    else ov_cat_u64(dst, max, h);
    ov_strcat(dst, max, ":");
    ov_cat_2d(dst, max, m);
    ov_strcat(dst, max, ":");
    ov_cat_2d(dst, max, s);
}

static void ov_fmt_tenths(char *dst, size_t max, int tenths, const char *unit) {
    if (tenths < 0) tenths = 0;
    dst[0] = 0;
    ov_cat_u64(dst, max, (uint64_t)(tenths / 10));
    ov_strcat(dst, max, ".");
    ov_cat_u64(dst, max, (uint64_t)(tenths % 10));
    ov_strcat(dst, max, unit);
}

static int64_t ov_now_ms(struct overlay_args *a) {
    struct ov_timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    if (a->clock_gettime && !a->clock_gettime(4 /* CLOCK_MONOTONIC on FreeBSD/PS5 */, &ts))
        return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (a->clock_gettime && !a->clock_gettime(1 /* CLOCK_MONOTONIC on Linux */, &ts))
        return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    return 0;
}

static void ov_fail(struct overlay_args *a, const char *what, const char *detail) {
    if (a->error[0]) return;
    ov_strcpy(a->error, sizeof a->error, what);
    if (detail && *detail) {
        ov_strcat(a->error, sizeof a->error, ": ");
        ov_strcat(a->error, sizeof a->error, detail);
    }
}

/* ---------- minimal flat JSON parser for GET /api/hud/state ---------- */
static const char *json_find_value(const char *json, const char *key) {
    if (!json || !key) return 0;
    size_t klen = ov_strlen(key);
    for (const char *p = json; *p; p++) {
        if (*p != '"') continue;
        size_t i = 0;
        while (i < klen && p[1 + i] == key[i]) i++;
        if (i == klen && p[1 + klen] == '"') {
            const char *q = p + 2 + klen;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
            if (*q == ':') {
                q++;
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
                return q;
            }
        }
    }
    return 0;
}

static int json_str(const char *json, const char *key, char *out, size_t max) {
    const char *v = json_find_value(json, key);
    if (!v || *v != '"') return 0;
    v++;
    size_t n = 0;
    while (*v && *v != '"' && n + 1 < max) {
        if (*v == '\\' && v[1]) {
            v++;
            if (*v == 'n') out[n++] = ' ';
            else out[n++] = *v;
            v++;
        } else {
            out[n++] = *v++;
        }
    }
    out[n] = 0;
    return 1;
}

static int json_i64(const char *json, const char *key, int64_t *out) {
    const char *v = json_find_value(json, key);
    if (!v) return 0;
    int neg = 0;
    if (*v == '-') { neg = 1; v++; }
    if (*v < '0' || *v > '9') return 0;
    int64_t val = 0;
    while (*v >= '0' && *v <= '9') { val = val * 10 + (*v - '0'); v++; }
    *out = neg ? -val : val;
    return 1;
}

/* "59.9" -> 599 */
static int json_x10(const char *json, const char *key, int *out) {
    const char *v = json_find_value(json, key);
    if (!v || *v < '0' || *v > '9') return 0;
    int whole = 0, frac = 0;
    while (*v >= '0' && *v <= '9') { whole = whole * 10 + (*v - '0'); v++; }
    if (*v == '.' && v[1] >= '0' && v[1] <= '9') frac = v[1] - '0';
    *out = whole * 10 + frac;
    return 1;
}

static int json_bool(const char *json, const char *key, int *out) {
    const char *v = json_find_value(json, key);
    if (!v) return 0;
    if (v[0] == 't' && v[1] == 'r' && v[2] == 'u' && v[3] == 'e') { *out = 1; return 1; }
    if (v[0] == 'f' && v[1] == 'a' && v[2] == 'l' && v[3] == 's' && v[4] == 'e') { *out = 0; return 1; }
    return 0;
}

void overlay_parse_hud_json(struct ov_shared_state *s, const char *json) {
    int64_t num = 0;
    int flag = 0;
    s->daemon_online = 1;
    json_str(json, "state", s->state, sizeof s->state);
    json_str(json, "output", s->output, sizeof s->output);
    json_str(json, "format", s->format, sizeof s->format);
    json_str(json, "resolution_fps", s->resolution_fps, sizeof s->resolution_fps);
    json_str(json, "visibility", s->privacy, sizeof s->privacy);
    json_str(json, "hotkey_label", s->hotkey_label, sizeof s->hotkey_label);
    json_str(json, "watch_url", s->watch_url, sizeof s->watch_url);
    json_str(json, "panel", s->panel, sizeof s->panel);
    json_str(json, "error", s->error, sizeof s->error);
    if (json_i64(json, "elapsed_sec", &num)) s->uptime = num;
    json_x10(json, "fps", &s->fps_x10);
    json_x10(json, "bitrate_mbps", &s->mbps_x10);
    if (json_i64(json, "drops", &num)) s->dropped = num;
    if (json_i64(json, "queued", &num)) s->queued = (int)num;
    if (json_i64(json, "queue", &num)) s->queue_max = (int)num;
    if (json_i64(json, "backlog", &num)) s->backlog = (int)num;
    if (json_i64(json, "audio_backlog", &num)) s->audio_backlog = (int)num;
    if (json_bool(json, "vp9_active", &flag)) s->video = flag;
    if (json_bool(json, "opus_active", &flag)) s->audio = flag;
    if (json_i64(json, "hotkey_mask", &num) && num > 0) s->hotkey_mask = (uint32_t)num;
    if (json_i64(json, "toggle_seq", &num)) {
        /* Only a count that went up is a request from the panel. A restarted daemon counts
         * from zero again, which must not open the menu. */
        if (s->toggle_seq_init && (int)num > s->last_toggle_seq) {
            s->open = !s->open;
            s->subpanel = OV_SUB_NONE;
            s->confirm_tile = -1;
            s->last_input_ms = 0; /* refreshed on next UI tick */
        }
        s->toggle_seq_init = 1;
        s->last_toggle_seq = (int)num;
    }
    s->seq++;
}

/* ---------- Mono reflection & PUI helpers ---------- */
struct mono_ctx {
    struct overlay_args *a;
    void *domain;
};

static void *mono_img(struct mono_ctx *m, const char *name, const char *file) {
    void *img = m->a->mono_image_loaded(name);
    if (img) return img;
    void *asm_obj = m->a->mono_domain_assembly_open(m->domain, file);
    return asm_obj ? m->a->mono_assembly_get_image(asm_obj) : 0;
}

static void *mono_method(struct mono_ctx *m, void *type, const char *name, int argc) {
    for (; type; type = m->a->mono_class_get_parent(type)) {
        void *fn = m->a->mono_class_get_method_from_name(type, name, argc);
        if (fn) return fn;
    }
    return 0;
}

/* Walks the class hierarchy via mono_class_get_methods to match exact name & arity. */
static void *mono_reflect_method(struct mono_ctx *m, void *type, const char *name, int want_argc, uint32_t *out_argc) {
    for (; type; type = m->a->mono_class_get_parent(type)) {
        void *iter = 0, *fn = 0;
        while ((fn = m->a->mono_class_get_methods(type, &iter)) != 0) {
            const char *mn = m->a->mono_method_get_name(fn);
            if (!mn || !ov_streq(mn, name)) continue;
            void *sig = m->a->mono_method_signature(fn);
            uint32_t argc = sig ? m->a->mono_signature_get_param_count(sig) : 0;
            if (want_argc < 0 || (int)argc == want_argc) {
                if (out_argc) *out_argc = argc;
                return fn;
            }
        }
    }
    return 0;
}

static int mono_invoke(struct mono_ctx *m, void *fn, void *obj, void **argv, void **res, const char *what) {
    void *exc = 0;
    if (!fn) { ov_fail(m->a, "missing", what); return 0; }
    void *r = m->a->mono_runtime_invoke(fn, obj, argv, &exc);
    if (exc) {
        ov_fail(m->a, what, m->a->mono_class_get_name(m->a->mono_object_get_class(exc)));
        return 0;
    }
    if (res) *res = r;
    return 1;
}

static int pui_has_prop(struct mono_ctx *m, void *type, const char *prop_name) {
    void *prop = 0;
    for (void *t = type; t && !prop; t = m->a->mono_class_get_parent(t))
        prop = m->a->mono_class_get_property_from_name(t, prop_name);
    return prop && m->a->mono_property_get_set_method(prop) != 0;
}

static int pui_get_bool(struct mono_ctx *m, void *type, void *obj, const char *prop_name, int def) {
    if (!obj || !type || !m->a->mono_property_get_get_method) return def;
    void *prop = 0;
    for (void *t = type; t && !prop; t = m->a->mono_class_get_parent(t))
        prop = m->a->mono_class_get_property_from_name(t, prop_name);
    void *getter = prop ? m->a->mono_property_get_get_method(prop) : 0;
    if (!getter) return def;
    void *exc = 0;
    void *boxed = m->a->mono_runtime_invoke(getter, obj, 0, &exc);
    if (!boxed || exc) return def;
    uint8_t *v = (uint8_t *)m->a->mono_object_unbox(boxed);
    return v ? (*v != 0) : def;
}

static int pui_set(struct mono_ctx *m, void *type, void *obj, const char *prop_name, void *val) {
    if (!obj || !type) return 0;
    void *prop = 0;
    for (void *t = type; t && !prop; t = m->a->mono_class_get_parent(t))
        prop = m->a->mono_class_get_property_from_name(t, prop_name);
    void *setter = prop ? m->a->mono_property_get_set_method(prop) : 0;
    if (!setter) return 0;
    void *argv[1] = {val};
    return mono_invoke(m, setter, obj, argv, 0, prop_name);
}

static void *pui_new(struct mono_ctx *m, void *type, const char *what) {
    void *obj = type ? m->a->mono_object_new(m->domain, type) : 0;
    if (!obj) { ov_fail(m->a, "cannot make", what); return 0; }
    return mono_invoke(m, mono_method(m, type, ".ctor", 0), obj, 0, 0, what) ? obj : 0;
}

static void pui_color(struct mono_ctx *m, void *pui_img, void *type, void *obj, const char *prop,
                      float r, float g, float b, float alpha) {
    if (!obj) return;
    void *c = m->a->mono_class_from_name(pui_img, "Sce.PlayStation.PUI", "UIColor");
    void *boxed = c ? m->a->mono_object_new(m->domain, c) : 0;
    void *val = boxed ? m->a->mono_object_unbox(boxed) : 0;
    void *argv[4] = {&r, &g, &b, &alpha};
    if (val && mono_invoke(m, mono_method(m, c, ".ctor", 4), val, argv, 0, "UIColor"))
        pui_set(m, type, obj, prop, val);
}

static void pui_place(struct mono_ctx *m, void *type, void *obj, float x, float y, float w, float h) {
    if (!obj) return;
    pui_set(m, type, obj, "X", &x);
    pui_set(m, type, obj, "Y", &y);
    pui_set(m, type, obj, "Width", &w);
    pui_set(m, type, obj, "Height", &h);
}

static void pui_visible(struct mono_ctx *m, void *widget_cls, void *obj, int vis) {
    if (!obj) return;
    uint8_t b = vis ? 1 : 0;
    if (!pui_set(m, widget_cls, obj, "Visible", &b)) {
        float a = vis ? 1.0f : 0.0f;
        pui_set(m, widget_cls, obj, "Alpha", &a);
    }
}

static void pui_append(struct mono_ctx *m, void *widget_cls, void *parent, void *child) {
    if (!parent || !child) return;
    void *argv[1] = {child};
    mono_invoke(m, mono_method(m, widget_cls, "AppendChild", 1), parent, argv, 0, "AppendChild");
}

static uint32_t gc_track(struct mono_ctx *m, struct ov_ui_widgets *u, void *obj) {
    if (!obj || u->handle_count >= OV_MAX_HANDLES) return 0;
    uint32_t h = m->a->mono_gchandle_new(obj, 0);
    if (h) u->handles[u->handle_count++] = h;
    return h;
}

static void *gc_get(struct mono_ctx *m, uint32_t h) {
    return h ? m->a->mono_gchandle_get_target(h) : 0;
}

static uint32_t make_panel(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t parent_h,
                           float x, float y, float w, float h, float r, float g, float b, float a) {
    void *p = pui_new(m, u->panel_cls, "Panel");
    if (!p) return 0;
    uint32_t ph = gc_track(m, u, p);
    pui_place(m, u->panel_cls, gc_get(m, ph), x, y, w, h);
    pui_color(m, u->pui_img, u->panel_cls, gc_get(m, ph), "BackgroundColor", r, g, b, a);
    if (parent_h) pui_append(m, u->widget_cls, gc_get(m, parent_h), gc_get(m, ph));
    return ph;
}

/* An ImageAsset of /user/data/ps5-stream/hud_<name>.png, loaded once. */
static uint32_t load_asset(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t *slot, const char *name) {
    if (*slot) return *slot;
    void *ctor = u->imageasset_cls ? mono_method(m, u->imageasset_cls, ".ctor", 1) : 0;
    void *obj = ctor ? m->a->mono_object_new(m->domain, u->imageasset_cls) : 0;
    uint32_t h = obj ? m->a->mono_gchandle_new(obj, 0) : 0;
    if (!h) { ov_fail(m->a, "cannot make", "ImageAsset"); return 0; }
    char file[64];
    ov_strcpy(file, sizeof file, "/user/data/ps5-stream/hud_");
    ov_strcat(file, sizeof file, name);
    ov_strcat(file, sizeof file, ".png");
    void *argv[1] = {m->a->mono_string_new(m->domain, file)};
    if (!mono_invoke(m, ctor, gc_get(m, h), argv, 0, "ImageAsset")) {
        m->a->mono_gchandle_free(h);
        return 0;
    }
    return *slot = h;
}

static uint32_t asset(struct mono_ctx *m, struct ov_ui_widgets *u, int which) {
    static const char NAMES[OV_ASSETS][12] = {
        "bg", "card_idle", "card_sel", "card_conf", "card_quit",
        "ico_stop", "ico_play", "ico_pause", "ico_lock", "ico_qr", "ico_stat", "ico_power",
        "dot_green", "dot_amber", "dot_red", "dot_gray", "yt_dash", "yt_rtmp", "banner", "sub"};
    return load_asset(m, u, &u->asset[which], NAMES[which]);
}

static uint32_t glyph_asset(struct mono_ctx *m, struct ov_ui_widgets *u, int face, int glyph) {
    char name[16];
    ov_strcpy(name, sizeof name, "g");
    ov_cat_u64(name, sizeof name, (uint64_t)face);
    ov_strcat(name, sizeof name, "_");
    ov_cat_u64(name, sizeof name, (uint64_t)glyph);
    return load_asset(m, u, &u->glyph_asset[face][glyph], name);
}

static void free_assets(struct mono_ctx *m, struct ov_ui_widgets *u) {
    for (int i = 0; i < OV_ASSETS; i++) {
        if (u->asset[i]) m->a->mono_gchandle_free(u->asset[i]);
        u->asset[i] = 0;
    }
    for (int f = 0; f < HUD_LIVE_FACES; f++)
        for (int g = 0; g < HUD_GLYPHS; g++) {
            if (u->glyph_asset[f][g]) m->a->mono_gchandle_free(u->glyph_asset[f][g]);
            u->glyph_asset[f][g] = 0;
        }
}

static void pui_set_image(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t box_h, uint32_t asset_h) {
    if (!box_h || !asset_h) return;
    pui_set(m, u->imagebox_cls, gc_get(m, box_h), "Image", gc_get(m, asset_h));
}

static uint32_t make_imagebox(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t parent_h,
                              float x, float y, float w, float h, uint32_t asset_h) {
    void *ib = pui_new(m, u->imagebox_cls, "ImageBox");
    if (!ib) return 0;
    uint32_t ibh = gc_track(m, u, ib);
    if (!ibh) return 0;
    pui_place(m, u->imagebox_cls, gc_get(m, ibh), x, y, w, h);
    pui_set_image(m, u, ibh, asset_h);
    if (parent_h) pui_append(m, u->widget_cls, gc_get(m, parent_h), gc_get(m, ibh));
    return ibh;
}

/* ---------- text: our own glyphs, so that widths are known and nothing is cut off ---------- */
/* The next character of a UTF-8 string as a glyph number. */
static int next_glyph(const char **p) {
    const uint8_t *s = (const uint8_t *)*p;
    if (s[0] < 0x80) {
        *p += 1;
        return s[0] >= 32 && s[0] < 127 ? s[0] - 32 : 0;
    }
    int n = 1;
    while ((s[n] & 0xc0) == 0x80) n++;
    *p += n;
    if (n == 3 && s[0] == 0xe2) { /* the hotkey arrows */
        if (s[1] == 0x96 && s[2] == 0xb6) return HUD_GLYPH_ARROW;
        if (s[1] == 0x97 && s[2] == 0x80) return HUD_GLYPH_ARROW + 1;
        if (s[1] == 0x96 && s[2] == 0xb2) return HUD_GLYPH_ARROW + 2;
        if (s[1] == 0x96 && s[2] == 0xbc) return HUD_GLYPH_ARROW + 3;
    }
    return '?' - 32;
}

/* Shows text in the run `id`: left edge (or centre) at x, centred on the line mid. Text
 * wider than max_w ends in two dots. */
static void run_text(struct mono_ctx *m, struct ov_ui_widgets *u, int id, uint32_t layer, int face,
                     int x, int mid, int centre, int max_w, const char *text) {
    static const uint8_t ADV[HUD_LIVE_FACES][HUD_GLYPHS] = HUD_ADVANCES;
    static const uint8_t WIDTH[HUD_LIVE_FACES][HUD_GLYPHS] = HUD_WIDTHS;
    struct ov_run *r = &u->runs[id];
    int height = face == HUD_FACE_STATUS ? HUD_H_STATUS : face == HUD_FACE_BODY ? HUD_H_BODY : HUD_H_SMALL;
    uint8_t glyphs[OV_RUN_MAX];
    int n = 0, q = 0, cut = 0;
    const char *p = text;
    while (*p) {
        int g = next_glyph(&p);
        if (n >= OV_RUN_MAX || q + ADV[face][g] > max_w * 4) { cut = 1; break; }
        glyphs[n++] = (uint8_t)g;
        q += ADV[face][g];
    }
    if (cut) {
        int dot = '.' - 32;
        while (n && (n + 2 > OV_RUN_MAX || q + 2 * ADV[face][dot] > max_w * 4)) q -= ADV[face][glyphs[--n]];
        for (int i = 0; i < 2; i++) { glyphs[n++] = (uint8_t)dot; q += ADV[face][dot]; }
    }
    int left = centre ? x - (q + 2) / 8 : x;
    int top = mid - height / 2;
    if (top != r->top) { /* a title moves between its one-line and two-line places */
        float fy = (float)top;
        for (int i = 0; i < r->made; i++) pui_set(m, u->imagebox_cls, gc_get(m, r->box[i]), "Y", &fy);
        r->top = top;
    }
    int pen = 0;
    for (int i = 0; i < n; i++) {
        int g = glyphs[i];
        int gx = left + (pen + 2) / 4 - HUD_GLYPH_PAD;
        pen += ADV[face][g];
        int want = g ? g + 1 : 0; /* a space needs no picture */
        if (i >= r->made) {
            r->box[i] = make_imagebox(m, u, layer, (float)gx, (float)top, (float)WIDTH[face][g],
                                      (float)height, 0);
            if (!r->box[i]) return;
            r->glyph[i] = 0;
            r->x[i] = (int16_t)gx;
            r->made = i + 1;
            if (!want) pui_visible(m, u->widget_cls, gc_get(m, r->box[i]), 0);
        }
        if (want && want != r->glyph[i]) {
            float fx = (float)gx, w = (float)WIDTH[face][g];
            pui_set(m, u->imagebox_cls, gc_get(m, r->box[i]), "X", &fx);
            pui_set(m, u->imagebox_cls, gc_get(m, r->box[i]), "Width", &w);
            pui_set_image(m, u, r->box[i], glyph_asset(m, u, face, g));
            pui_visible(m, u->widget_cls, gc_get(m, r->box[i]), 1);
            r->x[i] = (int16_t)gx;
        } else if (want && gx != r->x[i]) {
            float fx = (float)gx;
            pui_set(m, u->imagebox_cls, gc_get(m, r->box[i]), "X", &fx);
            r->x[i] = (int16_t)gx;
        } else if (!want && r->glyph[i]) {
            pui_visible(m, u->widget_cls, gc_get(m, r->box[i]), 0);
        }
        r->glyph[i] = (uint8_t)want;
    }
    for (int i = n; i < r->made; i++) {
        if (r->glyph[i]) pui_visible(m, u->widget_cls, gc_get(m, r->box[i]), 0);
        r->glyph[i] = 0;
    }
}

/* Reflects Widget removal methods and PUI.Application.Update signature once at startup. */

/* ---------- Observer hooks: record, never change ---------- */
#ifdef OVERLAY_BLOB
static uint64_t obs_record(int slot, void *a0, void *a1, void *a2, void *a3, void *a4, void *a5) {
    struct overlay_args *a = ctx_args();
    if (!a || !a->obs_hook[slot].trampoline) return 0;
    uint64_t (*orig)(void *, void *, void *, void *, void *, void *) =
        (uint64_t (*)(void *, void *, void *, void *, void *, void *))(uintptr_t)a->obs_hook[slot].trampoline;
    uint32_t at = __atomic_fetch_add(&a->obs_count, 1, __ATOMIC_RELAXED) % OV_OBS_LOG;
    struct ov_obs_event *e = &a->obs_log[at];
    e->slot = (uint32_t)slot; e->phase = 0;
    e->arg[0] = (uint64_t)(uintptr_t)a0; e->arg[1] = (uint64_t)(uintptr_t)a1; e->arg[2] = (uint64_t)(uintptr_t)a2;
    e->arg[3] = (uint64_t)(uintptr_t)a3; e->arg[4] = (uint64_t)(uintptr_t)a4; e->arg[5] = (uint64_t)(uintptr_t)a5;
    __atomic_store_n(&e->seq, 1, __ATOMIC_RELEASE);
    uint64_t r = orig(a0, a1, a2, a3, a4, a5);
    at = __atomic_fetch_add(&a->obs_count, 1, __ATOMIC_RELAXED) % OV_OBS_LOG;
    e = &a->obs_log[at];
    e->slot = (uint32_t)slot; e->phase = 1;
    e->arg[0] = r;
    __atomic_store_n(&e->seq, 1, __ATOMIC_RELEASE);
    return r;
}
#define OBS_HOOK(N) \
    static uint64_t obs_hook##N(void *a0, void *a1, void *a2, void *a3, void *a4, void *a5) { \
        return obs_record(N, a0, a1, a2, a3, a4, a5); \
    }
OBS_HOOK(0) OBS_HOOK(1) OBS_HOOK(2) OBS_HOOK(3) OBS_HOOK(4) OBS_HOOK(5)
OBS_HOOK(6) OBS_HOOK(7) OBS_HOOK(8) OBS_HOOK(9) OBS_HOOK(10) OBS_HOOK(11)
static uint64_t obs_hook_address(int i) {
    switch (i) {
    case 0: return (uint64_t)(uintptr_t)&obs_hook0;
    case 1: return (uint64_t)(uintptr_t)&obs_hook1;
    case 2: return (uint64_t)(uintptr_t)&obs_hook2;
    case 3: return (uint64_t)(uintptr_t)&obs_hook3;
    case 4: return (uint64_t)(uintptr_t)&obs_hook4;
    case 5: return (uint64_t)(uintptr_t)&obs_hook5;
    case 6: return (uint64_t)(uintptr_t)&obs_hook6;
    case 7: return (uint64_t)(uintptr_t)&obs_hook7;
    case 8: return (uint64_t)(uintptr_t)&obs_hook8;
    case 9: return (uint64_t)(uintptr_t)&obs_hook9;
    case 10: return (uint64_t)(uintptr_t)&obs_hook10;
    default: return (uint64_t)(uintptr_t)&obs_hook11;
    }
}
#else
static uint64_t obs_hook_address(int i) { (void)i; return 0; }
#endif

static void observe_add(struct mono_ctx *m, void *cls, const char *cname, const char *method) {
    struct overlay_args *a = m->a;
    void *iter = 0, *fn;
    while (cls && (fn = a->mono_class_get_methods(cls, &iter)) != 0) {
        const char *mn = a->mono_method_get_name(fn);
        if (!mn || !ov_streq(mn, method)) continue;
        for (int i = 0; i < OV_OBS_SLOTS; i++) {
            if (a->obs_hook[i].target) continue;
            void *native = a->mono_compile_method(fn);
            void *sig = a->mono_method_signature(fn);
            if (!native) return;
            a->obs_argc[i] = sig ? a->mono_signature_get_param_count(sig) : 0;
            a->obs_hook[i].target = (uint64_t)(uintptr_t)native;
            a->obs_name[i][0] = 0;
            ov_strcat(a->obs_name[i], sizeof a->obs_name[i], cname);
            ov_strcat(a->obs_name[i], sizeof a->obs_name[i], ".");
            ov_strcat(a->obs_name[i], sizeof a->obs_name[i], method);
            break;
        }
    }
}

static void observe_discover(struct mono_ctx *m) {
    void *cap = mono_img(m, "Sce.Vsh.ShellUI.CaptureMenu", "/system_ex/common_ex/lib/Sce.Vsh.ShellUI.CaptureMenu.dll");
    void *bro = mono_img(m, "Sce.Vsh.ShellUI.Broadcast", "/system_ex/common_ex/lib/Sce.Vsh.ShellUI.Broadcast.dll");
    void *ext = cap ? m->a->mono_class_from_name(cap, "Sce.Vsh.ShellUI.CaptureMenu", "ExtUtil") : 0;
    void *gls = bro ? m->a->mono_class_from_name(bro, "Sce.Vsh.ShellUI.Broadcast.Broadcaster.Core", "GlsShortCutCommandHandler") : 0;
    observe_add(m, gls, "Gls", "StartBroadcastFromGameTitle");
    observe_add(m, gls, "Gls", "StopBroadcastFromGameTitle");
    observe_add(m, ext, "Ext", "StartRecording");
    observe_add(m, ext, "Ext", "StopRecording");
    observe_add(m, ext, "Ext", "RestartRecording");
    observe_add(m, ext, "Ext", "CaptureVideoClip");
    observe_add(m, ext, "Ext", "SaveVideoClip");
    for (int i = 0; i < OV_OBS_SLOTS; i++)
        if (m->a->obs_hook[i].target) {
            m->a->obs_hook[i].hook = obs_hook_address(i);
            m->a->obs_hook[i].requested = 1;
        }
}

static int reflect_shell_ui(struct mono_ctx *m) {
    struct ov_ui_widgets *u = &m->a->ui;
    u->pui_img = mono_img(m, "Sce.PlayStation.PUI", "/system_ex/common_ex/lib/Sce.PlayStation.PUI.dll");
    u->shell_img = mono_img(m, "Sce.Vsh.ShellUI.AppSystem", "/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
    if (!u->pui_img || !u->shell_img) {
        ov_fail(m->a, "assembly not loaded", !u->pui_img ? "PUI" : "ShellUI.AppSystem");
        return 0;
    }
    u->layers_cls = m->a->mono_class_from_name(u->shell_img, "Sce.Vsh.ShellUI.AppSystem", "LayerManager");
    u->scene_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "Scene");
    u->widget_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "Widget");
    u->panel_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "Panel");
    u->imagebox_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "ImageBox");
    u->imageasset_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI", "ImageAsset");
    if (!u->imageasset_cls)
        u->imageasset_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "ImageAsset");
    if (!u->layers_cls || !u->scene_cls || !u->widget_cls || !u->panel_cls || !u->imagebox_cls) {
        ov_fail(m->a, "PUI class not found", 0);
        return 0;
    }

    /* Discover exact Widget detach method via mono_class_get_methods. */
    uint32_t argc = 0;
    void *dm = mono_reflect_method(m, u->widget_cls, "RemoveFromParent", 0, &argc);
    if (dm) {
        u->detach_method = dm;
        u->detach_kind = 1;
        ov_strcpy(u->detach_name, sizeof u->detach_name, "RemoveFromParent()");
    } else if ((dm = mono_reflect_method(m, u->widget_cls, "RemoveChild", 1, &argc)) != 0) {
        u->detach_method = dm;
        u->detach_kind = 2;
        ov_strcpy(u->detach_name, sizeof u->detach_name, "RemoveChild(1)");
    } else if ((dm = mono_reflect_method(m, u->widget_cls, "RemoveChild", 2, &argc)) != 0) {
        u->detach_method = dm;
        u->detach_kind = 3;
        ov_strcpy(u->detach_name, sizeof u->detach_name, "RemoveChild(2)");
    } else {
        u->detach_method = 0;
        u->detach_kind = 0;
        ov_strcpy(u->detach_name, sizeof u->detach_name, "Visible/Alpha");
    }

    /* The UI thread's tick is SceShellUI's own main task. NEVER hook anything in PUI or another
     * library that other programs load: a native patch is seen by them too, and they crash. */
    void *task_cls = m->a->mono_class_from_name(u->shell_img, "Sce.Vsh.ShellUI.AppMain", "MainTask");
    uint32_t upd_argc = 0;
    void *upd = task_cls ? mono_reflect_method(m, task_cls, "OnUpdate", 0, &upd_argc) : 0;
    if (upd) {
        void *native = m->a->mono_compile_method(upd);
        if (native) {
            m->a->update_hook.target = (uint64_t)(uintptr_t)native;
            ov_strcpy(m->a->update_sig, sizeof m->a->update_sig, "MainTask.OnUpdate");
        }
    }


    /* Observers: the Share menu's recording and broadcast methods, when the loader asks. */
    if (m->a->observe) observe_discover(m);

    /* Discover GamePad.GetData(int) in Core or PUI assembly for ShellUI-only pad polling. */
    void *core_img = mono_img(m, "Sce.PlayStation.Core", "/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
    void *gp_cls = core_img ? m->a->mono_class_from_name(core_img, "Sce.PlayStation.Core.Input", "GamePad") : 0;
    if (!gp_cls) gp_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.Input", "GamePad");
    if (gp_cls) {
        uint32_t gp_argc = 0;
        u->gamepad_get_data = mono_reflect_method(m, gp_cls, "GetData", 1, &gp_argc);
    }
    m->a->gp_found = u->gamepad_get_data ? 1 : 0;
    /* Record which PUI properties actually exist on Widget/Panel/Label. */
    m->a->diag_info[0] = 0;
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, "p:");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->panel_cls, "X") ? "X" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->panel_cls, "Y") ? "Y" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->panel_cls, "Width") ? "W" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->panel_cls, "Height") ? "H" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->panel_cls, "BackgroundColor") ? "B" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->widget_cls, "Visible") ? "V" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->widget_cls, "Alpha") ? "A" : "-");
    return 1;
}

/* Maps Sce.PlayStation.Core.Input.GamePadButtons to libScePad OV_BTN_* bitmask. */
static uint32_t psm_to_ov_buttons(uint32_t psm) {
    uint32_t out = 0;
    if (psm & 0x00000001u) out |= OV_BTN_LEFT;
    if (psm & 0x00000002u) out |= OV_BTN_UP;
    if (psm & 0x00000004u) out |= OV_BTN_RIGHT;
    if (psm & 0x00000008u) out |= OV_BTN_DOWN;
    if (psm & 0x00000040u) out |= OV_BTN_CIRCLE;
    if (psm & 0x00000080u) out |= OV_BTN_CROSS;
    if (psm & 0x00000400u) out |= OV_BTN_L1;
    if (psm & 0x00000800u) out |= OV_BTN_R1;
    if (psm & 0x00100000u) out |= OV_BTN_TOUCHPAD;
    return out;
}

static void poll_shell_gamepad(struct mono_ctx *m, int64_t now_ms) {
    /* Primary: privileged DualSense state polled by ps5-overlay.elf (works in-game). */
    uint32_t host_btn = m->a->host_buttons;
    if (host_btn || m->a->shared.prev_buttons) {
        (void)overlay_input_step(m->a, host_btn, now_ms);
        return;
    }
    void *fn = m->a->ui.gamepad_get_data;
    if (!fn) return;
    int dev = 0;
    void *argv[1] = {&dev};
    void *exc = 0;
    void *boxed = m->a->mono_runtime_invoke(fn, 0, argv, &exc);
    if (!boxed || exc) return;
    uint32_t *fields = (uint32_t *)m->a->mono_object_unbox(boxed);
    if (fields) {
        m->a->last_gp_raw = fields[0];
        (void)overlay_input_step(m->a, psm_to_ov_buttons(fields[0]), now_ms);
    }
}

static void detach_from_scene(struct mono_ctx *m, struct ov_ui_widgets *u) {
    void *rp = gc_get(m, u->root_panel);
    void *sr = gc_get(m, u->scene_root);
    if (!rp) return;
    if (u->detach_kind == 1 && u->detach_method) {
        mono_invoke(m, u->detach_method, rp, 0, 0, "RemoveFromParent");
    } else if (u->detach_kind == 2 && u->detach_method && sr) {
        void *argv[1] = {rp};
        mono_invoke(m, u->detach_method, sr, argv, 0, "RemoveChild");
    } else if (u->detach_kind == 3 && u->detach_method && sr) {
        uint8_t dispose = 1;
        void *argv[2] = {rp, &dispose};
        mono_invoke(m, u->detach_method, sr, argv, 0, "RemoveChild");
    } else {
        pui_visible(m, u->widget_cls, rp, 0);
    }
    u->visible = 0;
}

static void detach_root_widget(struct mono_ctx *m, struct ov_ui_widgets *u) {
    if (u->visible) detach_from_scene(m, u);
    for (int i = 0; i < u->handle_count; i++) {
        if (u->handles[i]) m->a->mono_gchandle_free(u->handles[i]);
        u->handles[i] = 0;
    }
    u->handle_count = 0;
    u->root_panel = 0;
    u->scene_root = 0;
    ov_zero(u->runs, sizeof u->runs);
    u->built = 0;
    u->visible = 0;
}

/* ---------- UI Tree Construction matching dump_work/overlay_mockup.jpg ---------- */
static int build_ui_tree(struct mono_ctx *m) {
    struct ov_ui_widgets *u = &m->a->ui;
    if (u->built) return 1;

    static const char LAYERS[4][16] = {"Notification", "Game", "TopMenu", "SystemOverlay"};
    void *scene = 0, *root = 0, *fallback_scene = 0;
    char fallback_name[16];
    fallback_name[0] = 0;
    void *find_m = mono_method(m, u->layers_cls, "FindContainerSceneByPath", 1);
    void *root_m = mono_method(m, u->scene_cls, "get_RootWidget", 0);
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, " s:");
    for (size_t i = 0; i < sizeof LAYERS / sizeof *LAYERS; i++) {
        void *path = m->a->mono_string_new(m->domain, LAYERS[i]);
        void *argv[1] = {path};
        void *sc = 0;
        if (mono_invoke(m, find_m, 0, argv, &sc, "FindContainerSceneByPath") && sc) {
            void *rw = 0;
            int vis = 0;
            if (mono_invoke(m, root_m, sc, 0, &rw, "RootWidget") && rw)
                vis = pui_get_bool(m, u->widget_cls, rw, "Visible", 1);
            ov_strcat(m->a->diag_info, sizeof m->a->diag_info, LAYERS[i]);
            ov_strcat(m->a->diag_info, sizeof m->a->diag_info, vis ? ":1," : ":0,");
            if (!fallback_scene) { fallback_scene = sc; ov_strcpy(fallback_name, sizeof fallback_name, LAYERS[i]); }
            if (!scene && vis) { scene = sc; ov_strcpy(u->scene_name, sizeof u->scene_name, LAYERS[i]); }
        }
    }
    if (!scene && fallback_scene) {
        scene = fallback_scene;
        ov_strcpy(u->scene_name, sizeof u->scene_name, fallback_name);
    }
    if (!scene) return 0;
    if (!mono_invoke(m, root_m, scene, 0, &root, "RootWidget") || !root)
        return 0;

    u->scene_root = gc_track(m, u, root);
    /* Nothing is shown before the root is appended to the scene, in paint_ui. */
    u->root_panel = make_panel(m, u, 0, 0, 0, 1920, 1080, 0.0f, 0.0f, 0.0f, 0.0f);
    if (!u->root_panel) return 0;
    if (!asset(m, u, OV_A_BG) || !asset(m, u, OV_A_CARD_IDLE) || !asset(m, u, OV_A_CARD_SEL)) return 0;
    make_imagebox(m, u, u->root_panel, BG_X, BG_Y, BG_W, BG_H, asset(m, u, OV_A_BG));

    /* Layers keep the draw order whenever glyphs are added later. */
    u->main_layer = make_panel(m, u, u->root_panel, 0, 0, 1920, 1080, 0.0f, 0.0f, 0.0f, 0.0f);
    u->sub_layer = make_panel(m, u, u->root_panel, 0, 0, 1920, 1080, 0.0f, 0.0f, 0.0f, 0.0f);
    u->banner_layer = make_panel(m, u, u->root_panel, 0, 0, 1920, 1080, 0.0f, 0.0f, 0.0f, 0.0f);

    u->status_dot = make_imagebox(m, u, u->main_layer, STATUS_DOT_X, TOP_MID - DOT_SIZE / 2, DOT_SIZE, DOT_SIZE,
                                  asset(m, u, OV_A_GRAY));
    u->output_image = make_imagebox(m, u, u->main_layer, YT_TEXT_X, BAR_MID - HUD_H_BRAND / 2,
                                    HUD_W_YOUTUBE + HUD_W_DASH + 4, HUD_H_BRAND, asset(m, u, OV_A_YT_DASH));
    u->vp9_dot = make_imagebox(m, u, u->main_layer, VIDEO_DOT_X, BAR_MID - DOT_SIZE / 2, DOT_SIZE, DOT_SIZE,
                               asset(m, u, OV_A_GRAY));
    u->opus_dot = make_imagebox(m, u, u->main_layer, AUDIO_DOT_X, BAR_MID - DOT_SIZE / 2, DOT_SIZE, DOT_SIZE,
                                asset(m, u, OV_A_GRAY));
    for (int i = 0; i < OV_TILES; i++) {
        u->tile_bg[i] = make_imagebox(m, u, u->main_layer, (float)(TILE_X(i) - TILE_GLOW),
                                      (float)(TILE_Y - TILE_GLOW), TILE_W + 2 * TILE_GLOW, TILE_H + 2 * TILE_GLOW,
                                      asset(m, u, OV_A_CARD_IDLE));
        u->tile_icon[i] = make_imagebox(m, u, u->main_layer, (float)(TILE_X(i) + (TILE_W - ICON_SIZE) / 2),
                                        TILE_ICON_Y, ICON_SIZE, ICON_SIZE, asset(m, u, OV_A_PLAY + (i > 0)));
    }
    make_imagebox(m, u, u->sub_layer, DECK_X, SUB_Y, DECK_W, SUB_H, asset(m, u, OV_A_SUB));
    pui_visible(m, u->widget_cls, gc_get(m, u->sub_layer), 0);
    make_imagebox(m, u, u->banner_layer, DECK_X, BANNER_Y, DECK_W, BANNER_H, asset(m, u, OV_A_BANNER));
    pui_visible(m, u->widget_cls, gc_get(m, u->banner_layer), 0);

    u->built = 1;
    u->visible = 0;
    return 1;
}

/* ---------- UI Refresh (runs strictly on SceShellUIMain inside Update hook) ---------- */
static int is_streaming(const struct ov_shared_state *s) {
    return s->daemon_online && (ov_streq(s->state, "LIVE") || ov_streq(s->state, "PAUSED") ||
                                ov_streq(s->state, "WAIT"));
}

static void sub_line(struct mono_ctx *m, struct ov_ui_widgets *u, int line, const char *text) {
    run_text(m, u, OV_T_SUB_LINE + line, u->sub_layer, line == SUB_LINES - 1 ? HUD_FACE_SMALL : HUD_FACE_BODY,
             SUB_TEXT_X, SUB_LINE_Y(line), 0, SUB_TEXT_W, text);
}

static void paint_subpanel(struct mono_ctx *m, struct ov_ui_widgets *u, const struct ov_shared_state *s,
                           const char *visibility) {
    char buf[256], part[32];
    if (s->subpanel == OV_SUB_NONE) {
        pui_visible(m, u->widget_cls, gc_get(m, u->sub_layer), 0);
        return;
    }
    run_text(m, u, OV_T_SUB_TITLE, u->sub_layer, HUD_FACE_STATUS, SUB_TEXT_X, SUB_TITLE_Y + HUD_H_STATUS / 2, 0,
             SUB_TEXT_W, s->subpanel == OV_SUB_LINK ? "Link / QR" : "Telemetry");
    if (s->subpanel == OV_SUB_LINK) {
        ov_strcpy(buf, sizeof buf, "YouTube:  ");
        ov_strcat(buf, sizeof buf, s->watch_url[0] ? s->watch_url : "no active broadcast");
        sub_line(m, u, 0, buf);
        ov_strcpy(buf, sizeof buf, "Web panel:  ");
        ov_strcat(buf, sizeof buf, s->panel[0] ? s->panel : "no network address");
        sub_line(m, u, 1, buf);
        ov_strcpy(buf, sizeof buf, "Visibility:  ");
        ov_strcat(buf, sizeof buf, visibility);
        sub_line(m, u, 2, buf);
        sub_line(m, u, 3, "Open the web panel on a phone to see the QR code.");
        sub_line(m, u, 4, "");
    } else {
        ov_strcpy(buf, sizeof buf, "State:  ");
        ov_strcat(buf, sizeof buf, s->daemon_online ? s->state : "OFFLINE");
        ov_strcat(buf, sizeof buf, "    Bitrate:  ");
        ov_fmt_tenths(part, sizeof part, s->mbps_x10, " Mbps");
        ov_strcat(buf, sizeof buf, part);
        ov_strcat(buf, sizeof buf, "    Capture:  ");
        ov_fmt_tenths(part, sizeof part, s->fps_x10, " fps");
        ov_strcat(buf, sizeof buf, part);
        sub_line(m, u, 0, buf);
        ov_strcpy(buf, sizeof buf, "VP9 Ring:  ");
        ov_strcat(buf, sizeof buf, s->video ? "active" : "idle");
        ov_strcat(buf, sizeof buf, ", backlog ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->backlog > 0 ? s->backlog : 0));
        ov_strcat(buf, sizeof buf, "    Opus 48k:  ");
        ov_strcat(buf, sizeof buf, s->audio ? "active" : "idle");
        ov_strcat(buf, sizeof buf, ", backlog ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->audio_backlog > 0 ? s->audio_backlog : 0));
        sub_line(m, u, 1, buf);
        ov_strcpy(buf, sizeof buf, "DASH queue:  ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->queued > 0 ? s->queued : 0));
        ov_strcat(buf, sizeof buf, " / ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->queue_max > 0 ? s->queue_max : 6));
        ov_strcat(buf, sizeof buf, "    Drops:  ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->dropped > 0 ? s->dropped : 0));
        sub_line(m, u, 2, buf);
        /* A long error takes two lines. */
        ov_strcpy(buf, sizeof buf, "Last error:  ");
        ov_strcat(buf, sizeof buf, s->error[0] ? s->error : "none");
        size_t n = ov_strlen(buf), at = n;
        if (n > 72)
            for (at = 72; at > 40 && buf[at] != ' '; at--) {}
        char rest[256];
        ov_strcpy(rest, sizeof rest, at < n ? buf + at + (buf[at] == ' ') : "");
        buf[at] = 0;
        sub_line(m, u, 3, buf);
        sub_line(m, u, 4, rest);
    }
    sub_line(m, u, 5, "Press O to return");
    pui_visible(m, u->widget_cls, gc_get(m, u->sub_layer), 1);
}

static void paint_ui(struct mono_ctx *m, const struct ov_shared_state *s, int64_t now_ms) {
    struct ov_ui_widgets *u = &m->a->ui;
    if (!s->open) {
        if (u->built) detach_root_widget(m, u);
        return;
    }
    if (!u->built && !build_ui_tree(m)) {
        detach_root_widget(m, u); /* try again from nothing at the next paint */
        return;
    }

    int is_paused = s->daemon_online && ov_streq(s->state, "PAUSED");
    int active = is_streaming(s);
    char buf[256];

    /* Top bar */
    const char *state = s->daemon_online ? s->state : "OFFLINE";
    int dot = !s->daemon_online || ov_streq(state, "ERROR") ? OV_A_RED
            : ov_streq(state, "LIVE") ? OV_A_GREEN
            : ov_streq(state, "PAUSED") || ov_streq(state, "WAIT") ? OV_A_AMBER : OV_A_GRAY;
    pui_set_image(m, u, u->status_dot, asset(m, u, dot));
    run_text(m, u, OV_T_STATUS, u->main_layer, HUD_FACE_STATUS, STATUS_X, TOP_MID, 0, TOP_DIV2 - STATUS_X - 6, state);
    run_text(m, u, OV_T_FORMAT, u->main_layer, HUD_FACE_STATUS, FORMAT_X, TOP_MID, 0,
             TOP_X + TOP_W - FORMAT_X - 12, s->format);
    ov_fmt_uptime(buf, sizeof buf, s->uptime);
    run_text(m, u, OV_T_TIMER, u->main_layer, HUD_FACE_STATUS, TIMER_TEXT_X, TOP_MID, 0,
             TIMER_X + TIMER_W - TIMER_TEXT_X - 8, buf);

    /* 6 tiles */
    const char *visibility = ov_streq(s->privacy, "public") ? "Public"
                           : ov_streq(s->privacy, "unlisted") ? "Unlisted" : "Private";
    for (int i = 0; i < OV_TILES; i++) {
        int confirm = (i == s->confirm_tile && now_ms < s->confirm_until_ms);
        int card = confirm ? OV_A_CARD_CONF : i == s->selected ? OV_A_CARD_SEL
                 : i == OV_TILE_QUIT ? OV_A_CARD_QUIT : OV_A_CARD_IDLE;
        int icon = i == OV_TILE_GO ? (active ? OV_A_STOP : OV_A_PLAY)
                 : i == OV_TILE_PAUSE ? (is_paused ? OV_A_PLAY : OV_A_PAUSE)
                 : i == OV_TILE_VISIBILITY ? OV_A_LOCK
                 : i == OV_TILE_LINK ? OV_A_QR : i == OV_TILE_TELEMETRY ? OV_A_STAT : OV_A_POWER;
        pui_set_image(m, u, u->tile_bg[i], asset(m, u, card));
        pui_set_image(m, u, u->tile_icon[i], asset(m, u, icon));
        const char *one = i == OV_TILE_GO ? (active ? "Stop" : "Go Live")
                        : i == OV_TILE_PAUSE ? (is_paused ? "Resume" : "Pause")
                        : i == OV_TILE_VISIBILITY ? visibility
                        : i == OV_TILE_LINK ? "Link / QR" : i == OV_TILE_TELEMETRY ? "Telemetry" : "Quit ELF";
        const char *two = (i == OV_TILE_GO && active) || (i == OV_TILE_PAUSE && !is_paused) ? "Stream" : "";
        int centre = TILE_X(i) + TILE_W / 2;
        run_text(m, u, OV_T_TILE + 2 * i, u->main_layer, HUD_FACE_BODY, centre,
                 *two ? TILE_LINE_1 : TILE_ONE_LINE, 1, TILE_W - 12, one);
        run_text(m, u, OV_T_TILE + 2 * i + 1, u->main_layer, HUD_FACE_BODY, centre, TILE_LINE_2, 1, TILE_W - 12, two);
    }

    /* Status bar */
    int rtmp = ov_streq(s->output, "rtmp");
    float width = (float)(HUD_W_YOUTUBE + (rtmp ? HUD_W_RTMP : HUD_W_DASH) + 4);
    pui_set(m, u->imagebox_cls, gc_get(m, u->output_image), "Width", &width);
    pui_set_image(m, u, u->output_image, asset(m, u, rtmp ? OV_A_YT_RTMP : OV_A_YT_DASH));
    ov_fmt_tenths(buf, sizeof buf, s->mbps_x10, " Mbps");
    run_text(m, u, OV_T_RATE, u->main_layer, HUD_FACE_BODY, RATE_X, RATE_MID, 0, BAR_DIV2 - RATE_X - 8, buf);
    buf[0] = 0;
    ov_cat_u64(buf, sizeof buf, (uint64_t)(s->dropped > 0 ? s->dropped : 0));
    ov_strcat(buf, sizeof buf, " Drops");
    run_text(m, u, OV_T_DROPS, u->main_layer, HUD_FACE_SMALL, RATE_X, DROPS_MID, 0, BAR_DIV2 - RATE_X - 8, buf);
    pui_set_image(m, u, u->vp9_dot, asset(m, u, s->video ? OV_A_GREEN : OV_A_GRAY));
    pui_set_image(m, u, u->opus_dot, asset(m, u, s->audio ? OV_A_GREEN : OV_A_GRAY));

    ov_strcpy(buf, sizeof buf, "Hold ");
    ov_strcat(buf, sizeof buf, s->hotkey_label[0] ? s->hotkey_label : "L1+R1+Touchpad");
    ov_strcat(buf, sizeof buf, " (2s)");
    run_text(m, u, OV_T_HINT, u->main_layer, HUD_FACE_BODY, HINT_TEXT_X + HUD_W_HOLD_LONGEST / 2,
             HINT_Y + HINT_H / 2, 1, HUD_W_HOLD_LONGEST, buf);

    /* Confirmation / feedback banner */
    buf[0] = 0;
    if (s->confirm_tile >= 0 && now_ms < s->confirm_until_ms) {
        int rem = (int)((s->confirm_until_ms - now_ms + 999) / 1000);
        ov_strcpy(buf, sizeof buf, "Press X again to confirm: ");
        ov_strcat(buf, sizeof buf, s->confirm_tile == OV_TILE_GO ? (active ? "Stop Stream" : "Go Live")
                                 : s->confirm_tile == OV_TILE_PAUSE ? (is_paused ? "Resume" : "Pause Stream")
                                 : "Quit ELF");
        ov_strcat(buf, sizeof buf, " (");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(rem > 0 ? rem : 1));
        ov_strcat(buf, sizeof buf, "s)    O Cancel");
    } else if (s->note[0] && now_ms < s->note_until_ms) {
        ov_strcpy(buf, sizeof buf, s->note);
    }
    if (buf[0])
        run_text(m, u, OV_T_BANNER, u->banner_layer, HUD_FACE_BODY, DECK_X + DECK_W / 2, BANNER_Y + BANNER_H / 2, 1,
                 DECK_W - 48, buf);
    pui_visible(m, u->widget_cls, gc_get(m, u->banner_layer), buf[0] != 0);

    paint_subpanel(m, u, s, visibility);

    /* Attached only when everything is in place. */
    if (!u->visible) {
        pui_append(m, u->widget_cls, gc_get(m, u->scene_root), gc_get(m, u->root_panel));
        u->visible = 1;
    }
}

void overlay_ui_tick(struct overlay_args *a) {
    if (!a || a->shared.ui_unloaded) return;
    a->update_ticks++;
    void *domain = a->mono_get_root_domain();
    if (!domain) return;
    struct mono_ctx m = {a, domain};
    int64_t now = ov_now_ms(a);

    if (a->shared.unload_requested) {
        detach_root_widget(&m, &a->ui);
        free_assets(&m, &a->ui);
        a->shared.ui_unloaded = 1;
        return;
    }

    poll_shell_gamepad(&m, now);

    /* Check auto-close (20s idle) and confirmation timeout (3s) on UI thread too. */
    struct ov_shared_state snap;
    spin_lock(&a->shared.lock);
    if (a->shared.open && a->shared.last_input_ms == 0) a->shared.last_input_ms = now;
    if (a->shared.open && a->shared.last_input_ms > 0 && now - a->shared.last_input_ms >= OV_IDLE_MS) {
        a->shared.open = 0;
        a->shared.subpanel = OV_SUB_NONE;
        a->shared.confirm_tile = -1;
        a->shared.seq++;
    }
    if (a->shared.confirm_tile >= 0 && now >= a->shared.confirm_until_ms) {
        a->shared.confirm_tile = -1;
        a->shared.seq++;
    }
    uint32_t seq = a->shared.seq;
    int need = (seq != a->ui.last_seq) || (a->shared.open && (now - a->ui.last_paint_ms >= 500));
    if (need) ov_copy(&snap, &a->shared, sizeof snap);
    spin_unlock(&a->shared.lock);

    if (need) {
        paint_ui(&m, &snap, now);
        a->ui.last_seq = seq;
        a->ui.last_paint_ms = now;
    }
}

/* ---------- Gamepad State Machine (called from SceShellUI pad hook) ---------- */
int overlay_input_step(struct overlay_args *a, uint32_t buttons, int64_t now_ms) {
    if (!a || a->shared.unload_requested) return 0;
    if (buttons & OV_BTN_SYSTEM) buttons = 0;

    spin_lock(&a->shared.lock);
    struct ov_shared_state *s = &a->shared;
    uint32_t combo = s->hotkey_mask ? s->hotkey_mask : OV_BTN_DEFAULT_COMBO;
    uint32_t pressed = buttons & ~s->prev_buttons;
    int was_open = s->open;

    /* 1. Release latch for toggle shortcut */
    if (s->hold_locked && !(buttons & s->hold_locked)) s->hold_locked = 0;

    /* 2. 2-second hold detection */
    if (s->hold_locked || (buttons & combo) != combo) {
        s->hold_since_ms = 0;
    } else if (!s->hold_since_ms) {
        s->hold_since_ms = now_ms;
    } else if (now_ms - s->hold_since_ms >= OV_HOLD_MS) {
        s->hold_locked = combo;
        s->hold_since_ms = 0;
        s->open = !s->open;
        s->subpanel = OV_SUB_NONE;
        s->confirm_tile = -1;
        s->last_input_ms = now_ms;
        s->seq++;
    }

    /* 3. Navigation while open (ignore while shortcut shoulders are held) */
    if (s->open && !s->hold_locked && (buttons & (OV_BTN_L1 | OV_BTN_R1)) != (OV_BTN_L1 | OV_BTN_R1)) {
        if (s->last_input_ms > 0 && now_ms - s->last_input_ms >= OV_IDLE_MS) {
            s->open = 0;
            s->subpanel = OV_SUB_NONE;
            s->confirm_tile = -1;
            s->seq++;
        } else if (s->confirm_tile >= 0 && now_ms >= s->confirm_until_ms) {
            s->confirm_tile = -1;
            s->seq++;
        }

        if (pressed & OV_BTN_CIRCLE) {
            s->last_input_ms = now_ms;
            if (s->subpanel != OV_SUB_NONE) s->subpanel = OV_SUB_NONE;
            else if (s->confirm_tile >= 0) s->confirm_tile = -1;
            else s->open = 0;
            s->seq++;
        } else if (s->subpanel == OV_SUB_NONE && (pressed & (OV_BTN_LEFT | OV_BTN_RIGHT))) {
            s->last_input_ms = now_ms;
            s->confirm_tile = -1;
            if (pressed & OV_BTN_LEFT) s->selected = (s->selected + OV_TILES - 1) % OV_TILES;
            else s->selected = (s->selected + 1) % OV_TILES;
            s->seq++;
        } else if (s->subpanel == OV_SUB_NONE && (pressed & OV_BTN_CROSS)) {
            s->last_input_ms = now_ms;
            int is_paused = s->daemon_online && ov_streq(s->state, "PAUSED");
            int is_active = is_streaming(s);
            int needs_confirm = (s->selected == OV_TILE_GO || s->selected == OV_TILE_PAUSE || s->selected == OV_TILE_QUIT);
            if (needs_confirm && (s->confirm_tile != s->selected || now_ms >= s->confirm_until_ms)) {
                s->confirm_tile = s->selected;
                s->confirm_until_ms = now_ms + OV_CONFIRM_MS;
                s->seq++;
            } else {
                s->confirm_tile = -1;
                if (s->selected == OV_TILE_GO) {
                    s->pending_action = is_active ? OV_ACT_STOP : OV_ACT_START;
                    ov_strcpy(s->note, sizeof s->note, is_active ? "Stopping stream..." : "Starting stream...");
                    s->note_until_ms = now_ms + OV_NOTE_MS;
                } else if (s->selected == OV_TILE_PAUSE) {
                    if (!is_active) {
                        ov_strcpy(s->note, sizeof s->note, "Only a running DASH stream can be paused");
                        s->note_until_ms = now_ms + OV_NOTE_MS;
                    } else {
                        s->pending_action = is_paused ? OV_ACT_RESUME : OV_ACT_PAUSE;
                        ov_strcpy(s->note, sizeof s->note, is_paused ? "Resuming stream..." : "Pausing stream...");
                        s->note_until_ms = now_ms + OV_NOTE_MS;
                    }
                } else if (s->selected == OV_TILE_VISIBILITY) {
                    if (is_active) {
                        ov_strcpy(s->note, sizeof s->note, "Visibility changes between broadcasts only");
                        s->note_until_ms = now_ms + OV_NOTE_MS;
                    } else {
                        const char *next = ov_streq(s->privacy, "private") ? "unlisted"
                                         : ov_streq(s->privacy, "unlisted") ? "public" : "private";
                        ov_strcpy(s->privacy, sizeof s->privacy, next);
                        ov_strcpy(s->pending_privacy, sizeof s->pending_privacy, next);
                        s->pending_action = OV_ACT_PRIVACY;
                    }
                } else if (s->selected == OV_TILE_LINK) {
                    s->subpanel = OV_SUB_LINK;
                } else if (s->selected == OV_TILE_TELEMETRY) {
                    s->subpanel = OV_SUB_TELEMETRY;
                } else if (s->selected == OV_TILE_QUIT) {
                    /* The network thread removes the widgets, then asks the daemon to quit. */
                    s->pending_action = OV_ACT_QUIT;
                    s->open = 0;
                }
                s->seq++;
            }
        }
    }

    if (was_open && !s->open) s->closing_mask = 1;
    if (!(buttons & OV_BTN_MENU_MASK)) s->closing_mask = 0;
    s->prev_buttons = buttons;
    int mask = s->open || s->closing_mask;
    spin_unlock(&a->shared.lock);
    return mask;
}

/* ---------- Native Hook Trampoline Target ---------- */
#ifdef OVERLAY_BLOB
static uint64_t hook_update(void *a0, void *a1, void *a2, void *a3) {
    struct overlay_args *a = ctx_args();
    uint64_t result = 0; /* MainTask.OnUpdate returns a bool: it must reach the caller */
    if (a && a->update_hook.trampoline) {
        uint64_t (*orig)(void *, void *, void *, void *) = (uint64_t (*)(void *, void *, void *, void *))(uintptr_t)a->update_hook.trampoline;
        result = orig(a0, a1, a2, a3);
    }
    overlay_ui_tick(a);
    return result;
}
#endif

/* ---------- Background HTTP Client (127.0.0.1:8083) ---------- */
static int http_exchange(struct overlay_args *a, const char *req, size_t req_len, char *resp, size_t resp_max) {
    if (!a->sock_open || !a->sock_connect || !a->sock_send || !a->sock_recv || !a->sock_close) return -1;
    int fd = a->sock_open(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
    if (fd < 0) return -1;
    if (a->sock_setsockopt) {
        struct ov_timeval tv = {2, 0};
        a->sock_setsockopt(fd, 0xffff /* SOL_SOCKET on FreeBSD */, 0x1006 /* SO_RCVTIMEO */, &tv, sizeof tv);
        a->sock_setsockopt(fd, 0xffff, 0x1005 /* SO_SNDTIMEO */, &tv, sizeof tv);
    }
    struct ov_sockaddr_in sa;
    ov_zero(&sa, sizeof sa);
    sa.sin_len = sizeof sa;
    sa.sin_family = 2; /* AF_INET */
    uint16_t port = a->port ? a->port : 8083;
    sa.sin_port = (uint16_t)((port >> 8) | (port << 8));
    sa.sin_addr = 0x0100007fu; /* 127.0.0.1 in network byte order (little-endian) */
    if (a->sock_connect(fd, &sa, sizeof sa) < 0) {
        a->sock_close(fd);
        return -1;
    }
    size_t sent = 0;
    while (sent < req_len) {
        int64_t w = a->sock_send(fd, req + sent, req_len - sent, 0);
        if (w <= 0) { a->sock_close(fd); return -1; }
        sent += (size_t)w;
    }
    size_t got = 0;
    while (got + 1 < resp_max) {
        int64_t r = a->sock_recv(fd, resp + got, resp_max - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    resp[got] = 0;
    a->sock_close(fd);
    return (int)got;
}

static const char *http_body(const char *resp) {
    for (const char *p = resp; p[0] && p[1] && p[2] && p[3]; p++)
        if (p[0] == '\r' && p[1] == '\n' && p[2] == '\r' && p[3] == '\n') return p + 4;
    return 0;
}

static void http_poll_state(struct overlay_args *a) {
    static const char req[] = "GET /api/hud/state HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    char resp[4096];
    int n = http_exchange(a, req, sizeof req - 1, resp, sizeof resp);
    const char *body = n > 0 ? http_body(resp) : 0;
    spin_lock(&a->shared.lock);
    if (body && *body == '{') {
        overlay_parse_hud_json(&a->shared, body);
    } else {
        a->shared.daemon_online = 0;
        a->shared.seq++;
    }
    spin_unlock(&a->shared.lock);
}

static void http_post_action(struct overlay_args *a, int action, const char *privacy) {
    const char *path = 0;
    char json_body[64];
    json_body[0] = 0;
    if (action == OV_ACT_START) { path = "/api/stream/start"; ov_strcpy(json_body, sizeof json_body, "{}"); }
    else if (action == OV_ACT_STOP) { path = "/api/stream/stop"; ov_strcpy(json_body, sizeof json_body, "{}"); }
    else if (action == OV_ACT_PAUSE) { path = "/api/pause"; ov_strcpy(json_body, sizeof json_body, "{\"paused\":true}"); }
    else if (action == OV_ACT_RESUME) { path = "/api/pause"; ov_strcpy(json_body, sizeof json_body, "{\"paused\":false}"); }
    else if (action == OV_ACT_PRIVACY) {
        path = "/api/config";
        ov_strcpy(json_body, sizeof json_body, "{\"privacy\":\"");
        ov_strcat(json_body, sizeof json_body, privacy);
        ov_strcat(json_body, sizeof json_body, "\"}");
    } else if (action == OV_ACT_QUIT) {
        path = "/api/quit";
        ov_strcpy(json_body, sizeof json_body, "{}");
    }
    if (!path) return;

    char req[512], resp[1024];
    ov_strcpy(req, sizeof req, "POST ");
    ov_strcat(req, sizeof req, path);
    ov_strcat(req, sizeof req, " HTTP/1.1\r\nHost: 127.0.0.1\r\nX-PS5Stream: 1\r\nContent-Type: application/json\r\nContent-Length: ");
    ov_cat_u64(req, sizeof req, (uint64_t)ov_strlen(json_body));
    ov_strcat(req, sizeof req, "\r\nConnection: close\r\n\r\n");
    ov_strcat(req, sizeof req, json_body);

    int n = http_exchange(a, req, ov_strlen(req), resp, sizeof resp);
    const char *body = n > 0 ? http_body(resp) : 0;
    char err[128];
    err[0] = 0;
    if (body && json_str(body, "error", err, sizeof err) && err[0]) {
        int64_t now = ov_now_ms(a);
        spin_lock(&a->shared.lock);
        ov_strcpy(a->shared.note, sizeof a->shared.note, err);
        a->shared.note_until_ms = now + OV_NOTE_MS;
        a->shared.seq++;
        spin_unlock(&a->shared.lock);
    }
}

/* ---------- Background Thread Entry ---------- */
void overlay_main(struct overlay_args *a) {
    if (a->detach_self && a->self) a->detach_self(a->self());
#ifndef OVERLAY_BLOB
    g_host_args = a;
#endif
    a->stage = OV_STAGE_RUNNING;
    /* Hidden until the shortcut is held or the panel asks. */
    a->shared.open = 0;
    a->shared.selected = 0;
    a->shared.subpanel = OV_SUB_NONE;
    a->shared.toggle_seq_init = 0;
    a->ui.visible = 0;
    a->shared.confirm_tile = -1;
    a->shared.hotkey_mask = OV_BTN_DEFAULT_COMBO;
    ov_strcpy(a->shared.hotkey_label, sizeof a->shared.hotkey_label, "L1+R1+Touchpad");
    ov_strcpy(a->shared.state, sizeof a->shared.state, "READY");
    ov_strcpy(a->shared.privacy, sizeof a->shared.privacy, "private");
    ov_strcpy(a->shared.format, sizeof a->shared.format, "VP9 1080p60");

    void *domain = a->mono_get_root_domain();
    void *thread = domain ? a->mono_thread_attach(domain) : 0;
    if (!thread) {
        ov_fail(a, "cannot attach to Mono", 0);
        a->done = 1;
        return;
    }

    struct mono_ctx m = {a, domain};
    if (!reflect_shell_ui(&m)) {
        a->mono_thread_detach(thread);
        a->done = 1;
        return;
    }
    a->stage = OV_STAGE_REFLECTED;

#ifdef OVERLAY_BLOB
    a->update_hook.hook = (uint64_t)(uintptr_t)&hook_update;
    if (a->update_hook.target) a->update_hook.requested = 1;

    /* Wait up to 5 seconds for loader to install trampoline. */
    for (int i = 0; i < 500 && !a->stop_requested; i++) {
        int waiting = a->update_hook.requested && !a->update_hook.installed;
        for (int k = 0; k < OV_OBS_SLOTS; k++)
            if (a->obs_hook[k].requested && !a->obs_hook[k].installed && i < 300) waiting = 1;
        if (!waiting) break;
        a->usleep(10000);
    }
#endif
    a->stage = OV_STAGE_HOOKED;

    /* Acquire SceShellUI's own DualSense handle (no patching of libScePad.sprx!). */
    if (a->pad_set_priv) (void)a->pad_set_priv(1);
    if (a->pad_user_id > 0 && a->pad_get_handle) a->pad_handle = a->pad_get_handle(a->pad_user_id, 0, 0);
    if (a->pad_handle < 0 && a->pad_user_id > 0 && a->pad_open) {
        uint8_t param[16];
        ov_zero(param, sizeof param);
        a->pad_handle = a->pad_open(a->pad_user_id, 0, 0, param);
    }

    /* Background network + pad polling loop (20 ms tick). */
    int poll_ticks = 0, quit = 0;
    while (!a->stop_requested && !a->shared.unload_requested) {
        if (a->pad_handle >= 0 && a->pad_read_state) {
            uint8_t pdata[256];
            ov_zero(pdata, sizeof pdata);
            if (a->pad_read_state(a->pad_handle, pdata) == 0) {
                uint32_t btn = *(uint32_t *)pdata;
                a->host_buttons = btn;
            }
        }
        int act = OV_ACT_NONE;
        char priv[12];
        priv[0] = 0;
        int is_open = 0, want_intercept = 0;

        spin_lock(&a->shared.lock);
        act = a->shared.pending_action;
        if (act != OV_ACT_NONE) {
            a->shared.pending_action = OV_ACT_NONE;
            ov_strcpy(priv, sizeof priv, a->shared.pending_privacy);
        }
        is_open = a->shared.open;
        want_intercept = a->shared.open || a->shared.closing_mask;
        spin_unlock(&a->shared.lock);

        /* Block game controller input while the HUD is open (or its closing button is still held). */
        if (a->pad_set_intercept && want_intercept != a->pad_intercepted) {
            (void)a->pad_set_intercept(want_intercept ? 1 : 0);
            a->pad_intercepted = want_intercept;
        }

        if (act == OV_ACT_QUIT) {
            quit = 1;
            break;
        }
        if (act != OV_ACT_NONE) {
            http_post_action(a, act, priv);
            http_poll_state(a);
            poll_ticks = 0;
        } else if (poll_ticks <= 0) {
            http_poll_state(a);
            poll_ticks = is_open ? 25 : 100; /* 500 ms when open, 2000 ms when closed */
        } else {
            poll_ticks--;
        }
        a->usleep(20000);
    }

    /* The game must not receive the X that confirmed Quit. */
    for (int i = 0; quit && i < 100 && !a->stop_requested; i++) {
        uint8_t pdata[256];
        ov_zero(pdata, sizeof pdata);
        if (a->pad_handle >= 0 && a->pad_read_state && a->pad_read_state(a->pad_handle, pdata) == 0)
            a->host_buttons = *(uint32_t *)pdata;
        if (!(a->host_buttons & OV_BTN_MENU_MASK)) break;
        a->usleep(10000);
    }

    /* Always release controller interception on exit. */
    if (a->pad_set_intercept && a->pad_intercepted) {
        (void)a->pad_set_intercept(0);
        a->pad_intercepted = 0;
    }

    /* Request clean UI removal on SceShellUIMain and wait up to 2 seconds. */
    a->shared.unload_requested = 1;
    for (int i = 0; i < 200 && !a->shared.ui_unloaded; i++) a->usleep(10000);

    /* Last, with the widgets gone from the scene: the daemon exits and takes the hook out. */
    if (quit) http_post_action(a, OV_ACT_QUIT, "");

    a->stage = OV_STAGE_UNLOADED;
    a->mono_thread_detach(thread);
    a->done = 1;
}

#ifdef OVERLAY_BLOB
__attribute__((section(".text.entry"), used)) void *overlay_entry(void *a) {
    overlay_main((struct overlay_args *)a);
    return 0;
}
#endif

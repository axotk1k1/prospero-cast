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

static void ov_fmt_mbps(char *dst, size_t max, int kbps) {
    if (kbps < 0) kbps = 0;
    int tenths = (kbps + 50) / 100;
    dst[0] = 0;
    ov_cat_u64(dst, max, (uint64_t)(tenths / 10));
    ov_strcat(dst, max, ".");
    ov_cat_u64(dst, max, (uint64_t)(tenths % 10));
    ov_strcat(dst, max, " Mbps");
}

static void ov_fmt_fps(char *dst, size_t max, int fps_x10) {
    if (fps_x10 < 0) fps_x10 = 0;
    dst[0] = 0;
    ov_cat_u64(dst, max, (uint64_t)(fps_x10 / 10));
    ov_strcat(dst, max, ".");
    ov_cat_u64(dst, max, (uint64_t)(fps_x10 % 10));
    ov_strcat(dst, max, " fps");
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

static int json_fps_x10(const char *json, const char *key, int *out) {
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
    json_str(json, "privacy", s->privacy, sizeof s->privacy);
    json_str(json, "hotkey", s->hotkey, sizeof s->hotkey);
    json_str(json, "hotkey_label", s->hotkey_label, sizeof s->hotkey_label);
    json_str(json, "broadcast", s->broadcast, sizeof s->broadcast);
    json_str(json, "panel", s->panel, sizeof s->panel);
    json_str(json, "error", s->error, sizeof s->error);
    if (json_i64(json, "uptime", &num)) s->uptime = num;
    if (json_i64(json, "width", &num)) s->width = (int)num;
    if (json_i64(json, "height", &num)) s->height = (int)num;
    json_fps_x10(json, "fps", &s->fps_x10);
    if (json_i64(json, "kbps", &num)) s->kbps = (int)num;
    if (json_i64(json, "dropped", &num)) s->dropped = num;
    if (json_i64(json, "queued", &num)) s->queued = (int)num;
    if (json_i64(json, "queue", &num)) s->queue_max = (int)num;
    if (json_i64(json, "backlog", &num)) s->backlog = (int)num;
    if (json_i64(json, "audio_backlog", &num)) s->audio_backlog = (int)num;
    if (json_bool(json, "video", &flag)) s->video = flag;
    if (json_bool(json, "audio", &flag)) s->audio = flag;
    if (json_i64(json, "hotkey_mask", &num) && num > 0) s->hotkey_mask = (uint32_t)num;
    if (json_i64(json, "toggle_seq", &num)) {
        if (!s->toggle_seq_init) {
            s->toggle_seq_init = 1;
            s->last_toggle_seq = (int)num;
        } else if ((int)num != s->last_toggle_seq) {
            s->last_toggle_seq = (int)num;
            s->open = !s->open;
            s->subpanel = OV_SUB_NONE;
            s->confirm_tile = -1;
            s->last_input_ms = 0; /* refreshed on next UI tick */
        }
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

static void pui_text(struct mono_ctx *m, void *label_cls, void *obj, const char *text) {
    if (!obj || !text) return;
    void *s = m->a->mono_string_new(m->domain, text);
    if (s) pui_set(m, label_cls, obj, "Text", s);
}

static void pui_append(struct mono_ctx *m, void *widget_cls, void *parent, void *child) {
    if (!parent || !child) return;
    void *argv[1] = {child};
    mono_invoke(m, mono_method(m, widget_cls, "AppendChild", 1), parent, argv, 0, "AppendChild");
}

static uint32_t gc_track(struct mono_ctx *m, struct ov_ui_widgets *u, void *obj) {
    if (!obj) return 0;
    uint32_t h = m->a->mono_gchandle_new(obj, 0);
    if (h && u->handle_count < OV_MAX_HANDLES) u->handles[u->handle_count++] = h;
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

static uint32_t make_label(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t parent_h,
                           float x, float y, float w, float h, const char *text,
                           float r, float g, float b, float a) {
    void *l = pui_new(m, u->label_cls, "Label");
    if (!l) return 0;
    uint32_t lh = gc_track(m, u, l);
    pui_place(m, u->label_cls, gc_get(m, lh), x, y, w, h);
    pui_text(m, u->label_cls, gc_get(m, lh), text);
    pui_color(m, u->pui_img, u->label_cls, gc_get(m, lh), "TextColor", r, g, b, a);
    if (parent_h) pui_append(m, u->widget_cls, gc_get(m, parent_h), gc_get(m, lh));
    return lh;
}

static void pui_set_font_size(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t lh, int size) {
    void *obj = gc_get(m, lh);
    if (!obj || !u->label_cls) return;
    /* Try Label.FontSize (int) directly, else mutate Label.Font (UIFont) Size property. */
    if (pui_set(m, u->label_cls, obj, "FontSize", &size)) return;
    if (!m->a->mono_property_get_get_method) return;
    void *prop = 0;
    for (void *t = u->label_cls; t && !prop; t = m->a->mono_class_get_parent(t))
        prop = m->a->mono_class_get_property_from_name(t, "Font");
    void *getter = prop ? m->a->mono_property_get_get_method(prop) : 0;
    if (!getter) return;
    void *exc = 0;
    void *font = m->a->mono_runtime_invoke(getter, obj, 0, &exc);
    if (!font || exc) return;
    void *fcls = m->a->mono_object_get_class(font);
    if (fcls && pui_set(m, fcls, font, "Size", &size))
        pui_set(m, u->label_cls, obj, "Font", font);
}

static uint32_t make_label_sz(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t parent_h,
                              float x, float y, float w, float h, int font_sz, const char *text,
                              float r, float g, float b, float a) {
    uint32_t lh = make_label(m, u, parent_h, x, y, w, h, text, r, g, b, a);
    if (lh && font_sz > 0) pui_set_font_size(m, u, lh, font_sz);
    return lh;
}

static void pui_center_label(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t lh) {
    if (!lh) return;
    int center = 1; /* HorizontalAlignment.Center */
    pui_set(m, u->label_cls, gc_get(m, lh), "HorizontalAlignment", &center);
}

static uint32_t load_image_asset(struct mono_ctx *m, struct ov_ui_widgets *u, const char *file) {
    if (!u->imagebox_cls) { ov_strcat(m->a->diag_info, sizeof m->a->diag_info, " !IB"); return 0; }
    if (!u->imageasset_cls) { ov_strcat(m->a->diag_info, sizeof m->a->diag_info, " !IA"); return 0; }
    void *ctor = mono_method(m, u->imageasset_cls, ".ctor", 1);
    if (!ctor) { ov_strcat(m->a->diag_info, sizeof m->a->diag_info, " !IAc"); return 0; }
    void *obj = m->a->mono_object_new(m->domain, u->imageasset_cls);
    if (!obj) return 0;
    uint32_t h = gc_track(m, u, obj);
    void *s = m->a->mono_string_new(m->domain, file);
    void *argv[1] = {s};
    void *exc = 0;
    m->a->mono_runtime_invoke(ctor, gc_get(m, h), argv, &exc);
    if (exc) {
        ov_strcat(m->a->diag_info, sizeof m->a->diag_info, " IA:");
        ov_strcat(m->a->diag_info, sizeof m->a->diag_info, m->a->mono_class_get_name(m->a->mono_object_get_class(exc)));
        return 0;
    }
    return h;
}

static void pui_set_image(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t box_h, uint32_t asset_h) {
    if (!box_h || !asset_h || !u->imagebox_cls) return;
    pui_set(m, u->imagebox_cls, gc_get(m, box_h), "Image", gc_get(m, asset_h));
}

static uint32_t make_imagebox(struct mono_ctx *m, struct ov_ui_widgets *u, uint32_t parent_h,
                              float x, float y, float w, float h, uint32_t asset_h) {
    if (!u->imagebox_cls || !asset_h) return 0;
    void *ib = pui_new(m, u->imagebox_cls, "ImageBox");
    if (!ib) return 0;
    uint32_t ibh = gc_track(m, u, ib);
    pui_place(m, u->imagebox_cls, gc_get(m, ibh), x, y, w, h);
    pui_set_image(m, u, ibh, asset_h);
    if (parent_h) pui_append(m, u->widget_cls, gc_get(m, parent_h), gc_get(m, ibh));
    return ibh;
}

/* Reflects Widget removal methods and PUI.Application.Update signature once at startup. */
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
    u->label_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "Label");
    u->imagebox_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "ImageBox");
    u->imageasset_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI", "ImageAsset");
    if (!u->imageasset_cls)
        u->imageasset_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI.UI2", "ImageAsset");
    if (!u->layers_cls || !u->scene_cls || !u->widget_cls || !u->panel_cls || !u->label_cls) {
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

    /* Discover PUI.Application.Update (or UISystem.Update) to run UI updates on SceShellUIMain. */
    void *app_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI", "Application");
    if (!app_cls) app_cls = m->a->mono_class_from_name(u->pui_img, "Sce.PlayStation.PUI", "UISystem");
    void *upd = 0;
    uint32_t upd_argc = 0;
    if (app_cls) {
        upd = mono_reflect_method(m, app_cls, "Update", -1, &upd_argc);
        if (!upd) upd = mono_reflect_method(m, app_cls, "OnUpdate", -1, &upd_argc);
    }
    if (upd) {
        void *native = m->a->mono_compile_method(upd);
        if (native) {
            m->a->update_hook.target = (uint64_t)(uintptr_t)native;
            ov_strcpy(m->a->update_sig, sizeof m->a->update_sig, "PUI.Application.Update");
        }
    }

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
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->label_cls, "Text") ? "T" : "-");
    ov_strcat(m->a->diag_info, sizeof m->a->diag_info, pui_has_prop(m, u->label_cls, "TextColor") ? "C" : "-");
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
    /* Full-screen transparent overlay root container (HUD elements inside are scaled to 75%). */
    u->root_panel = make_panel(m, u, 0, 0, 0, 1920, 1080, 0.0f, 0.0f, 0.0f, 0.0f);
    if (!u->root_panel) return 0;

    /* Try loading anti-aliased rounded glass PNG assets from /user/data/ps5-stream/. */
    uint32_t bg_asset = load_image_asset(m, u, "/user/data/ps5-stream/hud_bg.png");
    u->img_card_idle = load_image_asset(m, u, "/user/data/ps5-stream/hud_card_idle.png");
    u->img_card_sel  = load_image_asset(m, u, "/user/data/ps5-stream/hud_card_sel.png");
    u->img_card_conf = load_image_asset(m, u, "/user/data/ps5-stream/hud_card_conf.png");
    u->img_ico_stop  = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_stop.png");
    u->img_ico_play  = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_play.png");
    u->img_ico_pause = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_pause.png");
    u->img_dot_green = load_image_asset(m, u, "/user/data/ps5-stream/hud_dot_green.png");
    u->img_dot_amber = load_image_asset(m, u, "/user/data/ps5-stream/hud_dot_amber.png");
    u->img_dot_red   = load_image_asset(m, u, "/user/data/ps5-stream/hud_dot_red.png");
    u->img_dot_gray  = load_image_asset(m, u, "/user/data/ps5-stream/hud_dot_gray.png");
    u->use_images = (bg_asset && u->img_card_idle && u->img_card_sel && u->img_dot_green) ? 1 : 0;

    if (u->use_images) {
        /* 75% (-25%) centered geometry in 1920x1080 space: bg = 1146x488 at (387, 240). */
#define SX(x) (387.0f + ((float)(x) - 196.0f) * 0.75f)
#define SY(y) (240.0f + ((float)(y) - 156.0f) * 0.75f)
#define SW(w) ((float)(w) * 0.75f)
        make_imagebox(m, u, u->root_panel, SX(196), SY(156), SW(1528), SW(650), bg_asset);

        /* Top bar labels (compact 22px font) */
        make_label_sz(m, u, u->root_panel, SX(296), SY(198), 140, 34, 22, "Prospero", 1.0f, 1.0f, 1.0f, 1.0f);
        make_label_sz(m, u, u->root_panel, SX(438), SY(198), 75, 34, 22, "Cast", 0.25f, 0.78f, 1.0f, 1.0f);
        u->status_dot = make_imagebox(m, u, u->root_panel, SX(562), SY(204), SW(22), SW(22), u->img_dot_gray);
        u->status_label = make_label_sz(m, u, u->root_panel, SX(594), SY(198), 125, 34, 22, "READY", 0.96f, 0.98f, 1.0f, 1.0f);
        u->format_label = make_label_sz(m, u, u->root_panel, SX(754), SY(198), 220, 34, 22, "VP9 1080p60", 0.85f, 0.90f, 0.98f, 1.0f);
        u->timer_label = make_label_sz(m, u, u->root_panel, SX(1506), SY(198), 145, 34, 22, "00:00:00", 1.0f, 1.0f, 1.0f, 1.0f);

        /* 2. 6 Rounded Interactive Cards with crisp vector icons */
        uint32_t ico_lock  = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_lock.png");
        uint32_t ico_qr    = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_qr.png");
        uint32_t ico_stat  = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_stat.png");
        uint32_t ico_power = load_image_asset(m, u, "/user/data/ps5-stream/hud_ico_power.png");
        uint32_t init_icons[OV_TILES] = {u->img_ico_play, u->img_ico_pause, ico_lock, ico_qr, ico_stat, ico_power};
        static const char TITLES[OV_TILES][16] = {"Go Live", "Pause", "Private", "Link / QR", "Telemetry", "Quit ELF"};

        for (int i = 0; i < OV_TILES; i++) {
            float cx = 240.0f + (float)i * 242.0f;
            u->tile_bg[i] = make_imagebox(m, u, u->root_panel, SX(cx - 10.0f), SY(304.0f), SW(236.0f), SW(230.0f), u->img_card_idle);
            u->tile_border[i] = 0;
            u->tile_icon[i] = make_imagebox(m, u, u->root_panel, SX(cx + 68.0f), SY(336.0f), SW(80.0f), SW(80.0f), init_icons[i]);
            u->tile_title[i] = make_label_sz(m, u, u->root_panel, SX(cx + 2.0f), SY(436.0f), SW(212.0f), 38.0f, 22, TITLES[i], 0.96f, 0.98f, 1.0f, 1.0f);
            pui_center_label(m, u, u->tile_title[i]);
            u->tile_sub[i] = make_label_sz(m, u, u->root_panel, SX(cx + 2.0f), SY(480.0f), SW(212.0f), 26.0f, 17, "", 0.98f, 0.85f, 0.45f, 1.0f);
            pui_center_label(m, u, u->tile_sub[i]);
        }

        /* 3. Confirmation / Feedback Banner */
        u->banner_panel = make_panel(m, u, u->root_panel, SX(260), SY(558), SW(1400), SW(42), 0.16f, 0.28f, 0.56f, 0.92f);
        u->banner_label = make_label_sz(m, u, u->banner_panel, 16, 4, SW(1360), 28, 20, "", 1.0f, 0.95f, 0.72f, 1.0f);
        pui_center_label(m, u, u->banner_label);
        pui_visible(m, u->widget_cls, gc_get(m, u->banner_panel), 0);

        /* 4. Bottom Status Bar labels & circular dots */
        u->output_label = make_label_sz(m, u, u->root_panel, SX(334), SY(616), 215, 34, 21, "YouTube DASH", 1.0f, 1.0f, 1.0f, 1.0f);
        u->bitrate_label = make_label_sz(m, u, u->root_panel, SX(702), SY(596), 175, 28, 20, "0.0 Mbps", 0.96f, 0.98f, 1.0f, 1.0f);
        u->drops_label = make_label_sz(m, u, u->root_panel, SX(702), SY(634), 175, 26, 18, "0 Drops", 0.68f, 0.76f, 0.88f, 1.0f);
        make_label_sz(m, u, u->root_panel, SX(1032), SY(616), 150, 34, 21, "VP9 Ring", 0.94f, 0.97f, 1.0f, 1.0f);
        u->vp9_dot = make_imagebox(m, u, u->root_panel, SX(1214), SY(622), SW(22), SW(22), u->img_dot_gray);
        make_label_sz(m, u, u->root_panel, SX(1372), SY(616), 160, 34, 21, "Opus 48k", 0.94f, 0.97f, 1.0f, 1.0f);
        u->opus_dot = make_imagebox(m, u, u->root_panel, SX(1558), SY(622), SW(22), SW(22), u->img_dot_gray);

        /* 5. Bottom Hints text aligned with X / O circles in wider hud_bg.png */
        u->hints_label = make_label_sz(m, u, u->root_panel, SX(512), SY(735), 740, 32, 19,
                                       "Select         Back     |   Hold L1+R1+Touchpad (2s) Hide",
                                       0.88f, 0.92f, 0.98f, 1.0f);
#undef SX
#undef SY
#undef SW
    } else {
        /* Fallback Panel-only layout (used in host unit tests without PNG files). */
        uint32_t top_left = make_panel(m, u, u->root_panel, 220, 176, 820, 76, 0.06f, 0.08f, 0.16f, 0.92f);
        make_label(m, u, top_left, 24, 18, 240, 40, "ProsperoCast", 1.0f, 1.0f, 1.0f, 1.0f);
        u->status_dot = make_panel(m, u, top_left, 332, 29, 18, 18, 0.45f, 0.55f, 0.70f, 1.0f);
        u->status_label = make_label(m, u, top_left, 362, 18, 160, 40, "READY", 0.95f, 0.97f, 1.0f, 1.0f);
        u->format_label = make_label(m, u, top_left, 540, 18, 260, 40, "VP9 1080p60", 0.80f, 0.86f, 0.95f, 1.0f);
        uint32_t top_right = make_panel(m, u, u->root_panel, 1440, 176, 260, 76, 0.06f, 0.08f, 0.16f, 0.92f);
        u->timer_label = make_label(m, u, top_right, 36, 18, 190, 40, "00:00:00", 1.0f, 1.0f, 1.0f, 1.0f);
        uint32_t deck_frame = make_panel(m, u, u->root_panel, 216, 282, 1488, 276, 0.28f, 0.46f, 0.96f, 0.85f);
        uint32_t deck = make_panel(m, u, deck_frame, 4, 4, 1480, 268, 0.05f, 0.08f, 0.17f, 0.90f);
        static const char TITLES[OV_TILES][16] = {"Go Live", "Pause Stream", "Private", "Link / QR", "Telemetry", "Quit ELF"};
        for (int i = 0; i < OV_TILES; i++) {
            float tx = 24.0f + (float)i * 242.0f;
            u->tile_border[i] = make_panel(m, u, deck, tx, 26, 222, 216, 0.16f, 0.22f, 0.36f, 0.70f);
            u->tile_bg[i] = make_panel(m, u, u->tile_border[i], 3, 3, 216, 210, 0.09f, 0.12f, 0.22f, 0.92f);
            u->tile_icon[i] = make_label(m, u, u->tile_bg[i], 16, 28, 184, 52, "", 0.85f, 0.92f, 1.0f, 1.0f);
            u->tile_title[i] = make_label(m, u, u->tile_bg[i], 8, 108, 200, 44, TITLES[i], 0.95f, 0.97f, 1.0f, 1.0f);
            u->tile_sub[i] = make_label(m, u, u->tile_bg[i], 8, 156, 200, 34, "", 0.65f, 0.78f, 0.95f, 1.0f);
        }
        u->banner_panel = make_panel(m, u, u->root_panel, 220, 566, 1480, 48, 0.14f, 0.26f, 0.52f, 0.94f);
        u->banner_label = make_label(m, u, u->banner_panel, 24, 8, 1432, 32, "", 1.0f, 0.95f, 0.70f, 1.0f);
        pui_visible(m, u->widget_cls, gc_get(m, u->banner_panel), 0);
        uint32_t bot = make_panel(m, u, u->root_panel, 220, 622, 1480, 88, 0.06f, 0.08f, 0.16f, 0.92f);
        u->output_label = make_label(m, u, bot, 98, 24, 260, 40, "YouTube DASH", 1.0f, 1.0f, 1.0f, 1.0f);
        u->bitrate_label = make_label(m, u, bot, 410, 12, 240, 32, "0.0 Mbps", 0.96f, 0.98f, 1.0f, 1.0f);
        u->drops_label = make_label(m, u, bot, 410, 46, 240, 30, "0 Drops", 0.68f, 0.75f, 0.86f, 1.0f);
        make_label(m, u, bot, 790, 24, 180, 40, "VP9 Ring", 0.92f, 0.96f, 1.0f, 1.0f);
        u->vp9_dot = make_panel(m, u, bot, 976, 35, 18, 18, 0.45f, 0.50f, 0.58f, 1.0f);
        make_label(m, u, bot, 1140, 24, 180, 40, "Opus 48k", 0.92f, 0.96f, 1.0f, 1.0f);
        u->opus_dot = make_panel(m, u, bot, 1326, 35, 18, 18, 0.45f, 0.50f, 0.58f, 1.0f);
        uint32_t hints = make_panel(m, u, u->root_panel, 360, 734, 1200, 56, 0.05f, 0.07f, 0.13f, 0.90f);
        u->hints_label = make_label(m, u, hints, 24, 10, 1152, 36, "Select | Back | Hide", 0.84f, 0.89f, 0.96f, 1.0f);
    }

    /* 6. Subpanel overlay (Link / QR or Telemetry), scaled to 75%, hidden by default. */
    u->sub_panel = make_panel(m, u, u->root_panel, 450, 345, 1020, 195, 0.05f, 0.08f, 0.18f, 0.97f);
    u->sub_title = make_label_sz(m, u, u->sub_panel, 24, 14, 972, 34, 22, "", 0.35f, 0.80f, 1.0f, 1.0f);
    for (int i = 0; i < 5; i++)
        u->sub_lines[i] = make_label_sz(m, u, u->sub_panel, 24, 54.0f + (float)i * 26.0f, 972, 26, 19, "",
                                        0.92f, 0.95f, 1.0f, 1.0f);
    pui_visible(m, u->widget_cls, gc_get(m, u->sub_panel), 0);

    u->built = 1;
    u->visible = 0;
    return 1;
}

/* ---------- UI Refresh (runs strictly on SceShellUIMain inside Update hook) ---------- */
static void paint_ui(struct mono_ctx *m, const struct ov_shared_state *s, int64_t now_ms) {
    struct ov_ui_widgets *u = &m->a->ui;
    if (!s->open) {
        if (u->built) detach_root_widget(m, u);
        return;
    }
    if (!u->built && !build_ui_tree(m)) return;
    if (!u->visible) {
        pui_append(m, u->widget_cls, gc_get(m, u->scene_root), gc_get(m, u->root_panel));
        u->visible = 1;
    }

    int is_live = ov_streq(s->state, "live");
    int is_paused = ov_streq(s->state, "paused");
    int is_error = ov_streq(s->state, "error");
    int is_active = s->daemon_online && (is_live || is_paused || ov_streq(s->state, "connecting") || ov_streq(s->state, "waiting"));

    /* Status badge & dot */
    uint32_t dot_asset = u->img_dot_gray;
    const char *st_text = "READY";
    float dr = 0.45f, dg = 0.56f, db = 0.72f;
    if (!s->daemon_online) { dot_asset = u->img_dot_red; st_text = "OFFLINE"; dr = 0.92f; dg = 0.25f; db = 0.25f; }
    else if (is_live) { dot_asset = u->img_dot_green; st_text = "LIVE"; dr = 0.13f; dg = 0.90f; db = 0.42f; }
    else if (is_paused) { dot_asset = u->img_dot_amber; st_text = "PAUSED"; dr = 0.96f; dg = 0.62f; db = 0.05f; }
    else if (is_error) { dot_asset = u->img_dot_red; st_text = "ERROR"; dr = 0.94f; dg = 0.26f; db = 0.26f; }
    else if (is_active) { dot_asset = u->img_dot_amber; st_text = "WAIT"; dr = 0.30f; dg = 0.70f; db = 1.0f; }
    if (u->use_images) pui_set_image(m, u, u->status_dot, dot_asset);
    else pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->status_dot), "BackgroundColor", dr, dg, db, 1.0f);
    pui_text(m, u->label_cls, gc_get(m, u->status_label), st_text);

    pui_text(m, u->label_cls, gc_get(m, u->format_label), s->format[0] ? s->format : "VP9 1080p60");

    char buf[160];
    ov_fmt_uptime(buf, sizeof buf, s->uptime);
    pui_text(m, u->label_cls, gc_get(m, u->timer_label), buf);

    /* 6 Tiles */
    const char *vis_name = ov_streq(s->privacy, "public") ? "Public"
                         : ov_streq(s->privacy, "unlisted") ? "Unlisted" : "Private";
    const char *tile_titles[OV_TILES] = {
        is_active ? "Stop" : "Go Live",
        is_paused ? "Resume" : "Pause",
        vis_name,
        "Link / QR",
        "Telemetry",
        "Quit ELF"
    };

    for (int i = 0; i < OV_TILES; i++) {
        int sel = (i == s->selected);
        int conf = (i == s->confirm_tile && now_ms < s->confirm_until_ms);
        if (u->use_images) {
            pui_set_image(m, u, u->tile_bg[i], conf ? u->img_card_conf : sel ? u->img_card_sel : u->img_card_idle);
            if (i == OV_TILE_GO) pui_set_image(m, u, u->tile_icon[i], is_active ? u->img_ico_stop : u->img_ico_play);
            else if (i == OV_TILE_PAUSE) pui_set_image(m, u, u->tile_icon[i], is_paused ? u->img_ico_play : u->img_ico_pause);
        } else {
            if (conf) {
                pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->tile_border[i]), "BackgroundColor", 0.98f, 0.68f, 0.14f, 1.0f);
                pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->tile_bg[i]), "BackgroundColor", 0.34f, 0.22f, 0.06f, 0.95f);
            } else if (sel) {
                pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->tile_border[i]), "BackgroundColor", 0.22f, 0.62f, 1.0f, 1.0f);
                pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->tile_bg[i]), "BackgroundColor", 0.10f, 0.28f, 0.64f, 0.95f);
            } else {
                pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->tile_border[i]), "BackgroundColor", 0.16f, 0.22f, 0.36f, 0.65f);
                pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->tile_bg[i]), "BackgroundColor", 0.09f, 0.12f, 0.22f, 0.90f);
            }
        }
        pui_text(m, u->label_cls, gc_get(m, u->tile_title[i]), tile_titles[i]);
        pui_text(m, u->label_cls, gc_get(m, u->tile_sub[i]), conf ? "Press X again" : "");
    }

    /* Confirmation / feedback banner */
    if (s->confirm_tile >= 0 && now_ms < s->confirm_until_ms) {
        int rem = (int)((s->confirm_until_ms - now_ms + 999) / 1000);
        ov_strcpy(buf, sizeof buf, "Press X again to confirm ");
        ov_strcat(buf, sizeof buf, tile_titles[s->confirm_tile]);
        ov_strcat(buf, sizeof buf, " (");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(rem > 0 ? rem : 1));
        ov_strcat(buf, sizeof buf, "s)  |  O Cancel");
        pui_text(m, u->label_cls, gc_get(m, u->banner_label), buf);
        pui_visible(m, u->widget_cls, gc_get(m, u->banner_panel), 1);
    } else if (s->note[0] && now_ms < s->note_until_ms) {
        pui_text(m, u->label_cls, gc_get(m, u->banner_label), s->note);
        pui_visible(m, u->widget_cls, gc_get(m, u->banner_panel), 1);
    } else {
        pui_visible(m, u->widget_cls, gc_get(m, u->banner_panel), 0);
    }

    /* Bottom status bar */
    pui_text(m, u->label_cls, gc_get(m, u->output_label), ov_streq(s->output, "rtmp") ? "YouTube RTMP" : "YouTube DASH");
    ov_fmt_mbps(buf, sizeof buf, s->kbps);
    pui_text(m, u->label_cls, gc_get(m, u->bitrate_label), buf);

    buf[0] = 0;
    ov_cat_u64(buf, sizeof buf, (uint64_t)(s->dropped > 0 ? s->dropped : 0));
    ov_strcat(buf, sizeof buf, " Drops");
    pui_text(m, u->label_cls, gc_get(m, u->drops_label), buf);

    if (u->use_images) {
        pui_set_image(m, u, u->vp9_dot, s->video ? u->img_dot_green : u->img_dot_gray);
        pui_set_image(m, u, u->opus_dot, s->audio ? u->img_dot_green : u->img_dot_gray);
        ov_strcpy(buf, sizeof buf, "Select        Back     |   Hold ");
        ov_strcat(buf, sizeof buf, s->hotkey_label[0] ? s->hotkey_label : "L1+R1+Touchpad");
        ov_strcat(buf, sizeof buf, " (2s) Hide");
        pui_text(m, u->label_cls, gc_get(m, u->hints_label), buf);
    } else {
        if (s->video) pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->vp9_dot), "BackgroundColor", 0.13f, 0.90f, 0.42f, 1.0f);
        else pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->vp9_dot), "BackgroundColor", 0.40f, 0.46f, 0.55f, 1.0f);

        if (s->audio) pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->opus_dot), "BackgroundColor", 0.13f, 0.90f, 0.42f, 1.0f);
        else pui_color(m, u->pui_img, u->panel_cls, gc_get(m, u->opus_dot), "BackgroundColor", 0.40f, 0.46f, 0.55f, 1.0f);

        ov_strcpy(buf, sizeof buf, "< > Select  |  X OK  |  O Close  |  Hold ");
        ov_strcat(buf, sizeof buf, s->hotkey_label[0] ? s->hotkey_label : "L1+R1+Touchpad");
        ov_strcat(buf, sizeof buf, " (2s) - Hide");
        pui_text(m, u->label_cls, gc_get(m, u->hints_label), buf);
    }

    /* Subpanel: Link / QR or Telemetry */
    if (s->subpanel == OV_SUB_LINK) {
        pui_text(m, u->label_cls, gc_get(m, u->sub_title), "Link / QR  —  ProsperoCast");
        ov_strcpy(buf, sizeof buf, "YouTube Live:  ");
        ov_strcat(buf, sizeof buf, s->broadcast[0] ? s->broadcast : "No active broadcast");
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[0]), buf);

        ov_strcpy(buf, sizeof buf, "Web Panel / QR:  ");
        ov_strcat(buf, sizeof buf, s->panel[0] ? s->panel : "http://<ps5-ip>:8083/overlay");
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[1]), buf);

        ov_strcpy(buf, sizeof buf, "Visibility:  ");
        ov_strcat(buf, sizeof buf, vis_name);
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[2]), buf);

        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[3]), "Open the Web Panel URL on a phone to scan the QR code.");
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[4]), "Press O to return");
        pui_visible(m, u->widget_cls, gc_get(m, u->sub_panel), 1);
    } else if (s->subpanel == OV_SUB_TELEMETRY) {
        pui_text(m, u->label_cls, gc_get(m, u->sub_title), "Telemetry  —  YouTube DASH & Capture Rings");

        ov_strcpy(buf, sizeof buf, "Stream:  ");
        ov_strcat(buf, sizeof buf, s->state[0] ? s->state : "idle");
        ov_strcat(buf, sizeof buf, "  |  Bitrate: ");
        char mbps[32], fps[32];
        ov_fmt_mbps(mbps, sizeof mbps, s->kbps);
        ov_fmt_fps(fps, sizeof fps, s->fps_x10);
        ov_strcat(buf, sizeof buf, mbps);
        ov_strcat(buf, sizeof buf, "  |  Capture: ");
        ov_strcat(buf, sizeof buf, fps);
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[0]), buf);

        ov_strcpy(buf, sizeof buf, "VP9 Ring:  ");
        ov_strcat(buf, sizeof buf, s->video ? "ACTIVE" : "IDLE");
        ov_strcat(buf, sizeof buf, " (backlog ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->backlog > 0 ? s->backlog : 0));
        ov_strcat(buf, sizeof buf, ")  |  Opus 48k: ");
        ov_strcat(buf, sizeof buf, s->audio ? "ACTIVE" : "IDLE");
        ov_strcat(buf, sizeof buf, " (backlog ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->audio_backlog > 0 ? s->audio_backlog : 0));
        ov_strcat(buf, sizeof buf, ")");
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[1]), buf);

        ov_strcpy(buf, sizeof buf, "DASH Queue:  ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->queued > 0 ? s->queued : 0));
        ov_strcat(buf, sizeof buf, "/");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->queue_max > 0 ? s->queue_max : 6));
        ov_strcat(buf, sizeof buf, "  |  Drops: ");
        ov_cat_u64(buf, sizeof buf, (uint64_t)(s->dropped > 0 ? s->dropped : 0));
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[2]), buf);

        ov_strcpy(buf, sizeof buf, "Error:  ");
        ov_strcat(buf, sizeof buf, s->error[0] ? s->error : "None");
        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[3]), buf);

        pui_text(m, u->label_cls, gc_get(m, u->sub_lines[4]), "Press O to return");
        pui_visible(m, u->widget_cls, gc_get(m, u->sub_panel), 1);
    } else {
        pui_visible(m, u->widget_cls, gc_get(m, u->sub_panel), 0);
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
            int is_live = ov_streq(s->state, "live");
            int is_paused = ov_streq(s->state, "paused");
            int is_active = s->daemon_online && (is_live || is_paused ||
                            ov_streq(s->state, "connecting") || ov_streq(s->state, "waiting"));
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
                    s->pending_action = OV_ACT_QUIT;
                    s->open = 0;
                    s->unload_requested = 1;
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
static void hook_update(void *a0, void *a1, void *a2, void *a3) {
    struct overlay_args *a = ctx_args();
    if (a && a->update_hook.trampoline) {
        void (*orig)(void *, void *, void *, void *) = (void (*)(void *, void *, void *, void *))(uintptr_t)a->update_hook.trampoline;
        orig(a0, a1, a2, a3);
    }
    overlay_ui_tick(a);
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
    if (action == OV_ACT_START) { path = "/api/start"; ov_strcpy(json_body, sizeof json_body, "{}"); }
    else if (action == OV_ACT_STOP) { path = "/api/stop"; ov_strcpy(json_body, sizeof json_body, "{}"); }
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
    a->shared.confirm_tile = -1;
    a->shared.hotkey_mask = OV_BTN_DEFAULT_COMBO;
    ov_strcpy(a->shared.hotkey_label, sizeof a->shared.hotkey_label, "L1+R1+Touchpad");
    ov_strcpy(a->shared.state, sizeof a->shared.state, "idle");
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
        if (!a->update_hook.requested || a->update_hook.installed) break;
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
    int poll_ticks = 0;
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

        if (act != OV_ACT_NONE) {
            http_post_action(a, act, priv);
            if (act == OV_ACT_QUIT) break;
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

    /* Always release controller interception on exit. */
    if (a->pad_set_intercept && a->pad_intercepted) {
        (void)a->pad_set_intercept(0);
        a->pad_intercepted = 0;
    }

    /* Request clean UI removal on SceShellUIMain and wait up to 2 seconds. */
    a->shared.unload_requested = 1;
    for (int i = 0; i < 200 && !a->shared.ui_unloaded; i++) a->usleep(10000);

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

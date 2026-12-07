/* Runs inside SceShellUI: puts one panel with a line of text over the running game, waits,
 * takes it away. Every managed call goes through mono_runtime_invoke, so that a managed
 * exception is reported instead of unwinding through this code. Built freestanding into a
 * flat, position independent blob (box.ld): no libraries, no writable data. */
#include "box.h"

struct ui {
    struct box_args *a;
    void *domain;
};

static void fail(struct box_args *a, const char *what, const char *detail) {
    if (a->error[0]) return; /* the first one says most */
    size_t n = 0;
    while (*what && n < sizeof a->error - 1) a->error[n++] = *what++;
    if (detail && n < sizeof a->error - 3) {
        a->error[n++] = ':';
        a->error[n++] = ' ';
        while (*detail && n < sizeof a->error - 1) a->error[n++] = *detail++;
    }
    a->error[n] = 0;
}

static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void *method(struct ui *u, void *type, const char *name, int count) {
    for (; type; type = u->a->mono_class_get_parent(type)) {
        void *m = u->a->mono_class_get_method_from_name(type, name, count);
        if (m) return m;
    }
    return 0;
}

static void *reflect_method(struct ui *u, void *type, const char *name, int count, uint32_t *out_argc) {
    for (; type; type = u->a->mono_class_get_parent(type)) {
        void *iter = 0, *m = 0;
        while ((m = u->a->mono_class_get_methods(type, &iter)) != 0) {
            const char *mn = u->a->mono_method_get_name(m);
            if (!mn || !str_eq(mn, name)) continue;
            void *sig = u->a->mono_method_signature(m);
            uint32_t argc = sig ? u->a->mono_signature_get_param_count(sig) : 0;
            if (count < 0 || (int)argc == count) {
                if (out_argc) *out_argc = argc;
                return m;
            }
        }
    }
    return 0;
}

/* 1 when the call went through; result may be NULL. */
static int invoke(struct ui *u, void *m, void *object, void **arguments, void **result, const char *what) {
    void *exception = 0;
    if (!m) { fail(u->a, "missing", what); return 0; }
    void *r = u->a->mono_runtime_invoke(m, object, arguments, &exception);
    if (exception) {
        fail(u->a, what, u->a->mono_class_get_name(u->a->mono_object_get_class(exception)));
        return 0;
    }
    if (result) *result = r;
    return 1;
}

static int set(struct ui *u, void *type, void *object, const char *name, void *value) {
    void *property = 0;
    for (void *t = type; t && !property; t = u->a->mono_class_get_parent(t))
        property = u->a->mono_class_get_property_from_name(t, name);
    void *setter = property ? u->a->mono_property_get_set_method(property) : 0;
    void *arguments[1] = {value};
    return invoke(u, setter, object, arguments, 0, name);
}

/* Removes or hides a widget using whichever method Sce.PlayStation.PUI.UI2.Widget exposes. */
static int detach_widget(struct ui *u, void *widget_type, void *parent, void *panel) {
    uint32_t argc = 0;
    void *m = reflect_method(u, widget_type, "RemoveFromParent", 0, &argc);
    if (m) return invoke(u, m, panel, 0, 0, "RemoveFromParent");
    m = reflect_method(u, widget_type, "RemoveChild", 1, &argc);
    if (m) {
        void *args[1] = {panel};
        return invoke(u, m, parent, args, 0, "RemoveChild");
    }
    m = reflect_method(u, widget_type, "RemoveChild", 2, &argc);
    if (m) {
        uint8_t dispose = 1;
        void *args[2] = {panel, &dispose};
        return invoke(u, m, parent, args, 0, "RemoveChild");
    }
    uint8_t hidden = 0;
    if (set(u, widget_type, panel, "Visible", &hidden)) return 1;
    float alpha = 0.0f;
    return set(u, widget_type, panel, "Alpha", &alpha);
}

/* A new managed object whose constructor takes no arguments. */
static void *create(struct ui *u, void *type, const char *what) {
    void *object = type ? u->a->mono_object_new(u->domain, type) : 0;
    if (!object) { fail(u->a, "cannot make", what); return 0; }
    return invoke(u, method(u, type, ".ctor", 0), object, 0, 0, what) ? object : 0;
}

static void color(struct ui *u, void *pui, void *type, void *object, const char *name, float r, float g, float b,
                  float alpha) {
    void *c = u->a->mono_class_from_name(pui, "Sce.PlayStation.PUI", "UIColor"); /* a value type */
    void *boxed = c ? u->a->mono_object_new(u->domain, c) : 0;
    void *value = boxed ? u->a->mono_object_unbox(boxed) : 0;
    void *arguments[4] = {&r, &g, &b, &alpha};
    if (value && invoke(u, method(u, c, ".ctor", 4), value, arguments, 0, "UIColor")) set(u, type, object, name, value);
}

static void place(struct ui *u, void *type, void *object, float x, float y, float width, float height) {
    set(u, type, object, "X", &x);
    set(u, type, object, "Y", &y);
    set(u, type, object, "Width", &width);
    set(u, type, object, "Height", &height);
}

/* The image of a system assembly, normally loaded already. */
static void *image(struct ui *u, const char *name, const char *file) {
    void *found = u->a->mono_image_loaded(name);
    if (found) return found;
    void *assembly = u->a->mono_domain_assembly_open(u->domain, file);
    return assembly ? u->a->mono_assembly_get_image(assembly) : 0;
}

/* Lets the loader switch off the UI thread check while this thread touches widgets. */
static void leave_thread_check(struct ui *u) {
    void *core = image(u, "Sce.PlayStation.Core", "/system_ex/common_ex/lib/Sce.PlayStation.Core.dll");
    void *type = core ? u->a->mono_class_from_name(core, "Sce.PlayStation.Core.Runtime", "Diagnostics") : 0;
    void *check = type ? method(u, type, "CheckRunningOnMainThread", 0) : 0;
    void *code = check ? u->a->mono_compile_method(check) : 0;
    if (!code) return; /* not found: go on, an exception would name it */
    u->a->check_at = (uint64_t)(uintptr_t)code;
    for (int i = 0; i < 500 && !u->a->check_off; i++) u->a->usleep(10000);
}

static void show(struct ui *u) {
    struct box_args *a = u->a;
    void *pui = image(u, "Sce.PlayStation.PUI", "/system_ex/common_ex/lib/Sce.PlayStation.PUI.dll");
    void *shell = image(u, "Sce.Vsh.ShellUI.AppSystem", "/system_ex/common_ex/lib/Sce.Vsh.ShellUI.AppSystem.dll");
    if (!pui || !shell) { fail(a, "assembly not loaded", !pui ? "PUI" : "ShellUI.AppSystem"); return; }
    void *layers = a->mono_class_from_name(shell, "Sce.Vsh.ShellUI.AppSystem", "LayerManager");
    void *scene_type = a->mono_class_from_name(pui, "Sce.PlayStation.PUI.UI2", "Scene");
    void *widget_type = a->mono_class_from_name(pui, "Sce.PlayStation.PUI.UI2", "Widget");
    void *panel_type = a->mono_class_from_name(pui, "Sce.PlayStation.PUI.UI2", "Panel");
    void *label_type = a->mono_class_from_name(pui, "Sce.PlayStation.PUI.UI2", "Label");
    if (!layers || !scene_type || !widget_type || !panel_type || !label_type) { fail(a, "class not found", 0); return; }
    a->stage = BOX_ASSEMBLIES;
    leave_thread_check(u);

    void *path = a->mono_string_new(u->domain, "Game"), *scene = 0, *root = 0;
    void *arguments[1] = {path};
    if (!invoke(u, method(u, layers, "FindContainerSceneByPath", 1), 0, arguments, &scene, "FindContainerSceneByPath"))
        return;
    if (!scene) { fail(a, "no Game scene: is a game on screen?", 0); return; }
    if (!invoke(u, method(u, scene_type, "get_RootWidget", 0), scene, 0, &root, "RootWidget") || !root) {
        fail(a, "no root widget", 0);
        return;
    }
    a->stage = BOX_SCENE;

    void *panel = create(u, panel_type, "Panel");
    if (!panel) return;
    uint32_t held = a->mono_gchandle_new(panel, 1);
    place(u, panel_type, panel, 560, 40, 800, 120);
    color(u, pui, panel_type, panel, "BackgroundColor", 0.05f, 0.07f, 0.16f, 0.9f);
    void *label = create(u, label_type, "Label");
    if (label) {
        place(u, label_type, label, 32, 36, 736, 48);
        set(u, label_type, label, "Text", a->mono_string_new(u->domain, "ProsperoCast: overlay test"));
        color(u, pui, label_type, label, "TextColor", 1, 1, 1, 1);
        void *child[1] = {label};
        invoke(u, method(u, widget_type, "AppendChild", 1), panel, child, 0, "AppendChild");
    }
    void *child[1] = {panel};
    if (invoke(u, method(u, widget_type, "AppendChild", 1), root, child, 0, "AppendChild")) {
        a->stage = BOX_SHOWN;
        for (uint32_t i = 0; i < a->seconds * 10; i++) a->usleep(100000);
        if (detach_widget(u, widget_type, root, panel)) a->stage = BOX_REMOVED;
    }
    a->mono_gchandle_free(held);
}

void box_main(struct box_args *a) {
    a->detach_self(a->self());
    a->stage = BOX_STARTED;
    struct ui u = {a, a->mono_get_root_domain()};
    void *thread = u.domain ? a->mono_thread_attach(u.domain) : 0;
    if (thread) {
        show(&u);
        a->mono_thread_detach(thread);
    } else fail(a, "cannot attach to Mono", 0);
    a->done = 1;
}

#ifdef BOX_BLOB
__attribute__((section(".text.entry"), used)) void *box_entry(void *a) {
    box_main(a);
    return 0;
}
#endif

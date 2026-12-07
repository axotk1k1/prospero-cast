/* Runs the very blob the console probe copies into SceShellUI (build/box.bin), against a
 * pretend Mono: usage overlay_sim BLOB MODE, MODE one of ok, no-scene, throw. Prints what
 * the interface was told. */
#include "../tools/overlay_probe/box.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct thing {
    char name[64];
    struct thing *type;
    float value[4];
};
static const char *mode;
static struct thing *made(const char *name, struct thing *type) {
    struct thing *t = calloc(1, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name);
    t->type = type;
    return t;
}

static void *get_root_domain(void) { return made("domain", 0); }
static void *thread_attach(void *d) { (void)d; puts("attach"); return made("thread", 0); }
static void thread_detach(void *t) { (void)t; puts("detach"); }
static void *image_loaded(const char *n) { return strcmp(n, "Sce.PlayStation.Core") ? made(n, 0) : NULL; }
static void *assembly_open(void *d, const char *file) { (void)d; return made(file, 0); }
static void *assembly_get_image(void *a) { return a; }
static void *class_from_name(void *i, const char *ns, const char *n) { (void)i; (void)ns; return made(n, 0); }
/* Panel and Label inherit from Widget, where X and the child methods live. */
static void *class_get_parent(void *c) {
    struct thing *t = c;
    return strcmp(t->name, "Panel") && strcmp(t->name, "Label") ? NULL : made("Widget", 0);
}
static const char *class_get_name(void *c) { return ((struct thing *)c)->name; }
static void *method_from_name(void *c, const char *n, int count) {
    struct thing *t = c;
    (void)count;
    if ((!strcmp(n, "AppendChild") || !strcmp(n, "RemoveChild")) && strcmp(t->name, "Widget")) return NULL;
    return made(n, t);
}
static void *class_get_methods(void *c, void **iter) {
    struct thing *t = c;
    if (strcmp(t->name, "Widget")) return NULL;
    uintptr_t idx = (uintptr_t)*iter;
    if (idx == 0) {
        *iter = (void *)1;
        struct thing *m = made("RemoveChild", t);
        m->value[0] = 1.0f; /* param count = 1 */
        return m;
    }
    return NULL;
}
static const char *method_get_name(void *m) { return ((struct thing *)m)->name; }
static void *method_signature(void *m) { return m; }
static uint32_t signature_get_param_count(void *sig) { return (uint32_t)((struct thing *)sig)->value[0]; }
static void *property_from_name(void *c, const char *n) {
    struct thing *t = c;
    int own = !strcmp(n, "Text") || !strcmp(n, "TextColor") || !strcmp(n, "BackgroundColor");
    return own == !strcmp(t->name, "Widget") ? NULL : made(n, t);
}
static void *set_method(void *p) { return p; }
static uint8_t compiled[4] = {0x55};
static void *compile_method(void *m) { (void)m; return compiled; }
static void *runtime_invoke(void *method, void *object, void **args, void **exception) {
    struct thing *m = method, *o = object;
    const char *n = m->name;
    if (!strcmp(n, "FindContainerSceneByPath")) {
        printf("find %s\n", ((struct thing *)args[0])->name);
        if (!strcmp(mode, "throw")) { *exception = made("e", made("NotOnMainThread", 0)); return NULL; }
        return strcmp(mode, "no-scene") ? made("scene", 0) : NULL;
    }
    if (!strcmp(n, "get_RootWidget")) return made("root", 0);
    if (!strcmp(n, ".ctor")) {
        if (args) for (int i = 0; i < 4; i++) o->value[i] = *(float *)args[i]; /* UIColor */
        return NULL;
    }
    if (!strcmp(n, "AppendChild") || !strcmp(n, "RemoveChild"))
        printf("%s %s %s\n", n, o->name, ((struct thing *)args[0])->name);
    else if (!strcmp(n, "Text")) printf("set %s Text %s\n", o->name, ((struct thing *)args[0])->name);
    else if (!strcmp(n, "X") || !strcmp(n, "Width")) printf("set %s %s %.0f\n", o->name, n, *(float *)args[0]);
    return NULL;
}
static void *object_new(void *d, void *c) { (void)d; return made(((struct thing *)c)->name, c); }
static void *object_unbox(void *o) { return o; }
static void *object_get_class(void *o) { return ((struct thing *)o)->type; }
static void *string_new(void *d, const char *s) { (void)d; return made(s, 0); }
static uint32_t gchandle_new(void *o, int pinned) { (void)o; (void)pinned; puts("hold"); return 7; }
static void gchandle_free(uint32_t h) { printf("free %u\n", h); }

static struct box_args args;
static int nap(unsigned us) {
    (void)us;
    if (args.check_at && !args.check_off) {
        printf("check %s\n", args.check_at == (uint64_t)(uintptr_t)compiled ? "reported" : "wrong");
        args.check_off = 1;
    }
    return 0;
}
static int detach_self(void *t) { (void)t; return 0; }
static void *self(void) { return NULL; }

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    mode = argv[2];
    static uint8_t blob[1 << 16];
    FILE *f = fopen(argv[1], "rb");
    size_t n = f ? fread(blob, 1, sizeof blob, f) : 0;
    if (f) fclose(f);
    void *code = mmap(NULL, sizeof blob, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!n || code == MAP_FAILED) return 2;
    memcpy(code, blob, n);
    if (mprotect(code, sizeof blob, PROT_READ | PROT_EXEC)) return 2;
#define SET(name) args.mono_##name = name
    args.mono_get_root_domain = get_root_domain;
    SET(thread_attach); SET(thread_detach); SET(image_loaded); SET(class_from_name); SET(class_get_parent);
    args.mono_domain_assembly_open = assembly_open;
    args.mono_assembly_get_image = assembly_get_image;
    SET(class_get_name);
    args.mono_class_get_method_from_name = method_from_name;
    args.mono_class_get_methods = class_get_methods;
    args.mono_method_get_name = method_get_name;
    args.mono_method_signature = method_signature;
    args.mono_signature_get_param_count = signature_get_param_count;
    args.mono_class_get_property_from_name = property_from_name;
    args.mono_property_get_set_method = set_method;
    SET(compile_method); SET(runtime_invoke); SET(object_new); SET(object_unbox); SET(object_get_class);
    SET(string_new); SET(gchandle_new); SET(gchandle_free);
    args.usleep = nap;
    args.detach_self = detach_self;
    args.self = self;
    args.seconds = 1;
    ((void *(*)(void *))code)(&args);
    printf("stage %u done %u error %s\n", args.stage, args.done, args.error);
    return 0;
}

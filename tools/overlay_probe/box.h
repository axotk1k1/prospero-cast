/* What the loader hands to the code it puts into SceShellUI, and what comes back. */
#ifndef BOX_H
#define BOX_H
#include <stddef.h>
#include <stdint.h>

/* name, return type, parameters */
#define BOX_MONO(X)                                                                                \
    X(mono_get_root_domain, void *, (void))                                                        \
    X(mono_thread_attach, void *, (void *))                                                        \
    X(mono_thread_detach, void, (void *))                                                          \
    X(mono_image_loaded, void *, (const char *))                                                   \
    X(mono_domain_assembly_open, void *, (void *, const char *))                                   \
    X(mono_assembly_get_image, void *, (void *))                                                   \
    X(mono_class_from_name, void *, (void *, const char *, const char *))                          \
    X(mono_class_get_parent, void *, (void *))                                                     \
    X(mono_class_get_name, const char *, (void *))                                                 \
    X(mono_class_get_method_from_name, void *, (void *, const char *, int))                        \
    X(mono_class_get_methods, void *, (void *, void **))                                           \
    X(mono_method_get_name, const char *, (void *))                                                \
    X(mono_method_signature, void *, (void *))                                                     \
    X(mono_signature_get_param_count, uint32_t, (void *))                                          \
    X(mono_class_get_property_from_name, void *, (void *, const char *))                           \
    X(mono_property_get_set_method, void *, (void *))                                              \
    X(mono_compile_method, void *, (void *))                                                       \
    X(mono_runtime_invoke, void *, (void *, void *, void **, void **))                             \
    X(mono_object_new, void *, (void *, void *))                                                   \
    X(mono_object_unbox, void *, (void *))                                                         \
    X(mono_object_get_class, void *, (void *))                                                     \
    X(mono_string_new, void *, (void *, const char *))                                             \
    X(mono_gchandle_new, uint32_t, (void *, int))                                                  \
    X(mono_gchandle_free, void, (uint32_t))

enum box_stage { BOX_STARTED = 1, BOX_ASSEMBLIES, BOX_SCENE, BOX_SHOWN, BOX_REMOVED };

struct box_args {
#define BOX_FIELD(name, type, parameters) type (*name) parameters;
    BOX_MONO(BOX_FIELD)
#undef BOX_FIELD
    int (*usleep)(unsigned);
    int (*detach_self)(void *); /* scePthreadDetach and scePthreadSelf */
    void *(*self)(void);
    uint32_t seconds;           /* how long the box stays */
    /* handshake: the compiled thread check, for the loader to switch off meanwhile */
    volatile uint64_t check_at;
    volatile uint32_t check_off; /* set by the loader */
    volatile uint32_t stage;     /* enum box_stage */
    volatile uint32_t done;      /* 1: the code is about to return */
    char error[160];             /* "" or the first thing that went wrong */
};

void box_main(struct box_args *a);
#endif

/* Shared ABI between the ps5-overlay.elf loader and the freestanding SceShellUI blob.
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#ifndef SHELL_OVERLAY_H
#define SHELL_OVERLAY_H
#include <stddef.h>
#include <stdint.h>

/* Mono C API symbols resolved from libmonosgen-2.0.sprx inside SceShellUI. */
#define OVERLAY_MONO(X)                                                                            \
    X(mono_get_root_domain, void *, (void))                                                        \
    X(mono_thread_attach, void *, (void *))                                                        \
    X(mono_thread_detach, void, (void *))                                                          \
    X(mono_image_loaded, void *, (const char *))                                                   \
    X(mono_domain_assembly_open, void *, (void *, const char *))                                   \
    X(mono_assembly_get_image, void *, (void *))                                                   \
    X(mono_class_from_name, void *, (void *, const char *, const char *))                          \
    X(mono_class_get_parent, void *, (void *))                                                     \
    X(mono_class_get_name, const char *, (void *))                                                 \
    X(mono_class_get_methods, void *, (void *, void **))                                           \
    X(mono_method_get_name, const char *, (void *))                                                \
    X(mono_method_signature, void *, (void *))                                                     \
    X(mono_signature_get_param_count, uint32_t, (void *))                                          \
    X(mono_class_get_method_from_name, void *, (void *, const char *, int))                        \
    X(mono_class_get_property_from_name, void *, (void *, const char *))                           \
    X(mono_property_get_get_method, void *, (void *))                                              \
    X(mono_property_get_set_method, void *, (void *))                                              \
    X(mono_compile_method, void *, (void *))                                                       \
    X(mono_runtime_invoke, void *, (void *, void *, void **, void **))                             \
    X(mono_object_new, void *, (void *, void *))                                                   \
    X(mono_object_unbox, void *, (void *))                                                         \
    X(mono_object_get_class, void *, (void *))                                                     \
    X(mono_string_new, void *, (void *, const char *))                                             \
    X(mono_gchandle_new, uint32_t, (void *, int))                                                  \
    X(mono_gchandle_get_target, void *, (uint32_t))                                                \
    X(mono_gchandle_free, void, (uint32_t))

/* POSIX / libkernel functions resolved inside SceShellUI for the background network thread. */
struct ov_sockaddr_in {
    uint8_t sin_len;
    uint8_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t sin_zero[8];
};

struct ov_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct ov_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

/* PS5 libScePad button bitmasks (first uint32_t of ScePadData). */
#define OV_BTN_UP       0x00000010u
#define OV_BTN_RIGHT    0x00000020u
#define OV_BTN_DOWN     0x00000040u
#define OV_BTN_LEFT     0x00000080u
#define OV_BTN_L1       0x00000400u
#define OV_BTN_R1       0x00000800u
#define OV_BTN_CIRCLE   0x00002000u
#define OV_BTN_CROSS    0x00004000u
#define OV_BTN_TOUCHPAD 0x00100000u
#define OV_BTN_SYSTEM   0x80000000u
#define OV_BTN_DEFAULT_COMBO (OV_BTN_L1 | OV_BTN_R1 | OV_BTN_TOUCHPAD)
#define OV_BTN_MENU_MASK (OV_BTN_UP | OV_BTN_RIGHT | OV_BTN_DOWN | OV_BTN_LEFT | \
                          OV_BTN_L1 | OV_BTN_R1 | OV_BTN_CIRCLE | OV_BTN_CROSS | OV_BTN_TOUCHPAD)

#define OV_TILES 6
#define OV_HOLD_MS 2000
#define OV_CONFIRM_MS 3000
#define OV_IDLE_MS 20000
#define OV_NOTE_MS 4000

enum ov_tile {
    OV_TILE_GO = 0,
    OV_TILE_PAUSE = 1,
    OV_TILE_VISIBILITY = 2,
    OV_TILE_LINK = 3,
    OV_TILE_TELEMETRY = 4,
    OV_TILE_QUIT = 5
};

enum ov_subpanel {
    OV_SUB_NONE = 0,
    OV_SUB_LINK = 1,
    OV_SUB_TELEMETRY = 2
};

enum ov_action {
    OV_ACT_NONE = 0,
    OV_ACT_START = 1,
    OV_ACT_STOP = 2,
    OV_ACT_PAUSE = 3,
    OV_ACT_RESUME = 4,
    OV_ACT_PRIVACY = 5,
    OV_ACT_QUIT = 6
};

enum ov_stage {
    OV_STAGE_INIT = 0,
    OV_STAGE_RUNNING = 1,
    OV_STAGE_REFLECTED = 2,
    OV_STAGE_HOOKED = 3,
    OV_STAGE_UNLOADED = 4
};

struct ov_hook_slot {
    volatile uint64_t target;     /* native function address in SceShellUI */
    volatile uint64_t hook;       /* our replacement function address in code page */
    volatile uint64_t trampoline; /* executable trampoline to call original function */
    volatile uint32_t requested;  /* 1: blob asks loader to install this hook */
    volatile uint32_t installed;  /* 1: loader installed it */
    uint32_t orig_len;
    uint8_t orig[32];
};

/* Thread-safe shared state between background HTTP thread, pad hook, and UI Update hook. */
struct ov_shared_state {
    volatile uint32_t lock;
    volatile uint32_t seq;

    /* Telemetry from GET /api/hud/state */
    int daemon_online;
    char state[16];
    char output[12];
    char format[32];
    char privacy[12];
    char hotkey[16];
    char hotkey_label[32];
    char broadcast[128];
    char panel[128];
    char error[128];
    int64_t uptime;
    int width;
    int height;
    int fps_x10;
    int kbps;
    int64_t dropped;
    int queued;
    int queue_max;
    int backlog;
    int audio_backlog;
    int video;
    int audio;
    uint32_t hotkey_mask;

    /* Interactive HUD state */
    int open;
    int selected;
    int subpanel;
    int confirm_tile;
    int64_t confirm_until_ms;
    int64_t last_input_ms;
    char note[128];
    int64_t note_until_ms;

    /* Queued HTTP POST action for background thread */
    int pending_action;
    char pending_privacy[12];

    /* Input latch state (used by pad hook) */
    int64_t hold_since_ms;
    uint32_t hold_locked;
    uint32_t prev_buttons;
    int closing_mask;
    int last_toggle_seq;
    int toggle_seq_init;

    /* Shutdown handshake */
    volatile int unload_requested;
    volatile int ui_unloaded;
};

/* Widget tree GCHandles owned exclusively by SceShellUIMain inside PUI.Application.Update.
 * Every MonoObject is stored as a GC handle (never raw pointers) because Mono SGen moves objects! */
#define OV_MAX_HANDLES 96
struct ov_ui_widgets {
    int built;
    int visible;
    int use_images;
    uint32_t last_seq;
    int64_t last_paint_ms;
    uint32_t handles[OV_MAX_HANDLES];
    int handle_count;

    uint32_t scene_root;
    uint32_t root_panel;

    /* Preloaded ImageAssets (GCHandles) */
    uint32_t img_card_idle;
    uint32_t img_card_sel;
    uint32_t img_card_conf;
    uint32_t img_ico_stop;
    uint32_t img_ico_play;
    uint32_t img_ico_pause;
    uint32_t img_dot_green;
    uint32_t img_dot_amber;
    uint32_t img_dot_red;
    uint32_t img_dot_gray;

    /* Top bar */
    uint32_t status_dot;
    uint32_t status_label;
    uint32_t format_label;
    uint32_t timer_label;

    /* 6 tiles */
    uint32_t tile_border[OV_TILES];
    uint32_t tile_bg[OV_TILES];
    uint32_t tile_icon[OV_TILES];
    uint32_t tile_title[OV_TILES];
    uint32_t tile_sub[OV_TILES];

    /* Confirmation / feedback banner */
    uint32_t banner_panel;
    uint32_t banner_label;

    /* Bottom status bar */
    uint32_t output_label;
    uint32_t bitrate_label;
    uint32_t drops_label;
    uint32_t vp9_dot;
    uint32_t opus_dot;

    /* Hints bar */
    uint32_t hints_label;

    /* Subpanel (Link / QR or Telemetry) */
    uint32_t sub_panel;
    uint32_t sub_title;
    uint32_t sub_lines[5];

    /* Reflected Mono metadata pointers (unmanaged, never moved by GC) */
    void *pui_img;
    void *shell_img;
    void *layers_cls;
    void *scene_cls;
    void *widget_cls;
    void *panel_cls;
    void *label_cls;
    void *imagebox_cls;
    void *imageasset_cls;
    void *detach_method;
    void *gamepad_get_data; /* Sce.PlayStation.Core.Input.GamePad.GetData(int) */
    int detach_kind; /* 1=RemoveFromParent(0), 2=RemoveChild(1), 3=RemoveChild(2), 0=Visible/Alpha only */
    char detach_name[32];
    char scene_name[32];
};

struct overlay_args {
#define OV_FIELD(name, type, parameters) type (*name) parameters;
    OVERLAY_MONO(OV_FIELD)
#undef OV_FIELD

    /* libkernel / POSIX functions */
    int (*usleep)(unsigned);
    int (*clock_gettime)(int, struct ov_timespec *);
    int (*detach_self)(void *);
    void *(*self)(void);
    int (*sock_open)(int, int, int);
    int (*sock_connect)(int, const void *, uint32_t);
    int64_t (*sock_send)(int, const void *, size_t, int);
    int64_t (*sock_recv)(int, void *, size_t, int);
    int (*sock_close)(int);
    int (*sock_setsockopt)(int, int, int, const void *, uint32_t);

    /* Read-only function pointers into SceShellUI's libScePad.sprx (NEVER patched!) */
    int (*pad_set_priv)(int);
    int (*pad_set_intercept)(int);
    int (*pad_open)(int, int, int, const void *);
    int (*pad_get_handle)(int, int, int);
    int (*pad_read_state)(int, void *);
    int pad_user_id;
    int pad_handle;
    int pad_intercepted;

    /* Daemon connection */
    uint16_t port; /* 8083 */
    uint16_t pad0;

    /* Hook slots installed by loader */
    struct ov_hook_slot update_hook;
    struct ov_hook_slot pad_state_hook;
    struct ov_hook_slot pad_read_hook;

    /* Shared state and UI widgets */
    struct ov_shared_state shared;
    struct ov_ui_widgets ui;

    /* Loader <-> blob handshake & diagnostics */
    volatile uint32_t stage;
    volatile uint32_t stop_requested;
    volatile uint32_t done;
    volatile uint32_t host_buttons; /* polled by loader via scePadSetProcessPrivilege(1) */
    volatile uint32_t update_ticks;
    volatile uint32_t gp_found;
    volatile uint32_t last_gp_raw;
    char diag_info[128];
    char update_sig[64];
    char error[160];
};

/* Host-testable entry points */
void overlay_main(struct overlay_args *a);
int overlay_input_step(struct overlay_args *a, uint32_t buttons, int64_t now_ms);
void overlay_ui_tick(struct overlay_args *a);
void overlay_parse_hud_json(struct ov_shared_state *s, const char *json);
#endif

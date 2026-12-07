/* Polls the controller every 20 ms on the host build (buttons read as hex from the file
 * named by PS5STREAM_PAD). On PS5, controller interception lives in the SceShellUI overlay. */
#include "pad_hotkey.h"
#include "app.h"
#include "menu.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define BUTTON_UP 0x00000010u
#define BUTTON_RIGHT 0x00000020u
#define BUTTON_DOWN 0x00000040u
#define BUTTON_LEFT 0x00000080u
#define BUTTON_L1 0x00000400u
#define BUTTON_R1 0x00000800u
#define BUTTON_CIRCLE 0x00002000u
#define BUTTON_CROSS 0x00004000u
#define BUTTON_TOUCHPAD 0x00100000u
#define BUTTON_INTERCEPTED 0x80000000u /* the system has taken the controller */
/* What must be let go after the menu has closed before the game gets the controller back. */
#define MENU_BUTTONS (BUTTON_UP | BUTTON_RIGHT | BUTTON_DOWN | BUTTON_LEFT | BUTTON_L1 | BUTTON_R1 | \
                      BUTTON_CIRCLE | BUTTON_CROSS | BUTTON_TOUCHPAD)

#define POLL_MS 20
#define RETRY_MS 2000
#define HOLD_MS 2000

static const struct { uint32_t bit; enum menu_key key; } KEYS[] = {
    {BUTTON_LEFT, KEY_LEFT}, {BUTTON_RIGHT, KEY_RIGHT}, {BUTTON_CROSS, KEY_CROSS}, {BUTTON_CIRCLE, KEY_CIRCLE}};

static pthread_t thread;
static atomic_int stopping, toggle_asked;
static int running;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void sleep_ms(int ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&t, NULL);
}

/* ---------- the controller ---------- */
#ifdef __PROSPERO__
/* Controller interception on PS5 lives in the SceShellUI overlay, not in game memory. */
static void pad_prepare(void) {}
static void pad_release(void) {}
static int pad_read(const struct config *c, uint32_t combo, int mask, uint32_t *buttons) {
    (void)c; (void)combo; (void)mask; (void)buttons;
    return -1;
}
#else
static const char *simulation;
static void pad_prepare(void) {}
static void pad_release(void) {}
static int pad_read(const struct config *c, uint32_t combo, int mask, uint32_t *buttons) {
    (void)c; (void)combo;
    static int masked;
    if (mask != masked) log_line("pad: game input %s", (masked = mask) ? "held" : "released");
    FILE *f = fopen(simulation, "r");
    if (!f) return -1;
    unsigned value = 0;
    if (fscanf(f, "%x", &value) != 1) value = 0;
    fclose(f);
    *buttons = value;
    return 0;
}
#endif

static void *watch(void *unused) {
    (void)unused;
#ifdef __PROSPERO__
    extern void *scePthreadSelf(void);
    extern int scePthreadSetprio(void *, int);
    (void)scePthreadSetprio(scePthreadSelf(), 767);
#endif
    pad_prepare();
    int64_t since = 0; /* when the combination was first seen whole */
    uint32_t locked = 0, chosen = 0; /* locked: the shortcut that fired and is not let go yet */
    int seen = 0, closing = 0; /* closing: the menu has gone, its buttons are still down */
    uint32_t before = ~0u; /* what is already down at the start is not a press */
    while (!atomic_load(&stopping)) {
        uint32_t buttons = 0;
        if (atomic_exchange(&toggle_asked, 0)) {
            if (menu_is_open()) menu_close("the panel");
            else {
                log_line("menu asked for by the panel");
                menu_open(now_ms());
            }
        }
        struct config c = config_get(); /* a new choice counts from the next poll on */
        uint32_t combo = hotkey_find(c.overlay_hotkey)->mask;
        if (combo != chosen) {
            chosen = combo;
            since = 0;
        }
        if (pad_read(&c, combo, menu_is_open() || closing, &buttons)) {
            since = 0;
            before = ~0u;
            closing = 0;
            menu_tick(now_ms());
#ifdef __PROSPERO__
            sleep_ms(POLL_MS); /* a game may start reading again at any moment */
#else
            for (int i = 0; i < RETRY_MS / POLL_MS && !atomic_load(&stopping) && !atomic_load(&toggle_asked); i++)
                sleep_ms(POLL_MS);
#endif
            continue;
        }
        if (buttons & BUTTON_INTERCEPTED) buttons = 0;
        if (buttons && !seen) {
            seen = 1;
            log_line("pad: buttons are being received");
        }
        int64_t now = now_ms();
        int was_open = menu_is_open();
        if (!(buttons & locked)) locked = 0; /* all of it let go */
        if (locked || (buttons & combo) != combo) since = 0;
        else if (!since) since = now;
        else if (now - since >= HOLD_MS) {
            locked = combo;
            since = 0;
            if (menu_is_open()) menu_close("the shortcut");
            else menu_open(now);
        }
        /* Nothing steers the menu while the shortcut is being formed or let go. */
        if (!locked && (buttons & (BUTTON_L1 | BUTTON_R1)) != (BUTTON_L1 | BUTTON_R1))
            for (size_t i = 0; i < sizeof KEYS / sizeof *KEYS; i++)
                if (buttons & ~before & KEYS[i].bit) menu_key(KEYS[i].key, now);
        menu_tick(now);
        if (was_open && !menu_is_open()) closing = 1;
        if (!(buttons & MENU_BUTTONS)) closing = 0;
        before = buttons;
        sleep_ms(POLL_MS);
    }
    menu_close("the end");
    pad_release();
    return NULL;
}

void pad_start(int port, const char *data_dir) {
    menu_set_panel(port);
    (void)data_dir;
#ifndef __PROSPERO__
    simulation = getenv("PS5STREAM_PAD");
    if (!simulation) return;
#endif
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    running = !pthread_create(&thread, &attr, watch, NULL);
    pthread_attr_destroy(&attr);
    if (!running) log_line("pad: could not start a thread");
}

int pad_menu_toggle(void) {
    if (!running) return -1;
    atomic_store(&toggle_asked, 1);
    return 0;
}

void pad_stop(void) {
    if (!running) return;
    atomic_store(&stopping, 1);
    pthread_join(thread, NULL);
    running = 0;
}

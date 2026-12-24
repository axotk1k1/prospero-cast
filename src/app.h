/* Shared declarations: logging, notifications, configuration. */
#ifndef APP_H
#define APP_H
#include <stddef.h>

#define APP_NAME "prospero-cast" /* the process and file name */
#define APP_TITLE "ProsperoCast"
#define APP_VERSION "0.1.0"
#define APP_PORT 8083

/* log.c: a ring of recent lines (shown in the panel) plus a size-capped file.
 * Callers never pass the stream key. */
void log_open(const char *path);
void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
size_t log_json(char *out, size_t max); /* JSON array of the newest lines */
void notify(const char *ru, const char *en);

/* json.c */
size_t json_escape(char *out, size_t max, const char *in);
/* Reads one member of a flat object. Strings are unescaped; numbers and booleans are
 * copied as text. Returns 1 when found, 0 when absent, -1 on bad input or no room. */
int json_get(const char *json, const char *key, char *out, size_t max);
/* A scalar inside nested objects and arrays, e.g. "items.0.snippet.title". Same results. */
int json_path(const char *json, const char *path, char *out, size_t max);

/* Cuts a trailing half character off text that was truncated by bytes. */
void utf8_trim(char *text);

/* config.c */
#define URL_MAX 512
#define KEY_MAX 256
#define DESCRIPTION_MAX 3604 /* 900 characters of any script */
struct config {
    char url[URL_MAX];
    char key[KEY_MAX];
    char dash[URL_MAX]; /* YouTube DASH ingestion URL: secret, like the key */
    char output[8];     /* "rtmp" or "dash" */
    char title[320];    /* of broadcasts the panel creates */
    char description[DESCRIPTION_MAX];
    char privacy[10];   /* "private", "unlisted" or "public" */
    int kids;           /* the owner's "made for kids" declaration */
    int title_auto;     /* the title is "<game> Streaming Gameplay", made when the broadcast is */
    char overlay_hotkey[10]; /* an id of HOTKEYS */
    char preset[16];
    int audio, volume;
    char lang[4];
};
struct preset { const char *id; int width, height, fps, kbps, level; };
/* The buttons (libScePad masks) that, held together, open and close the overlay. */
struct hotkey { const char *id; unsigned mask; const char *label; };
extern const struct hotkey HOTKEYS[5]; /* the first is the default */
const struct hotkey *hotkey_find(const char *id);
extern const struct preset PRESETS[4];
const struct preset *preset_find(const char *id);
void config_init(const char *dir);
/* True when the file <data dir>/off-<name> exists: a part of the program is switched off for
 * finding out which one disturbs something ("overlay", "pad", "game"). */
int feature_off(const char *name);
struct config config_get(void);
/* Applies the members present in a JSON body and saves. Returns NULL or an error text. */
const char *config_apply(const char *json);

/* The title of the broadcast: with title_auto, "<game> Streaming Gameplay" for the game that is
 * running (else the written title). */
void config_title(const struct config *c, char *out, size_t max);

/* game.c: the game in the foreground ("" and 0 when none) and the system software version, "12.40". */
int game_current(char *name, size_t max);
void firmware_text(char *out, size_t max);

/* Creates the directories a file lives in (mode 0755); ones that exist are left alone. */
void make_parents(const char *file);
/* Replaces a file that holds secrets: owner only, never half written, directories made as
 * needed, on disk before it takes the old one's place. 0 on success, else -1 and errno. */
int save_private(const char *path, const char *text, size_t length);

/* trust.c: certificates for TLS. Returns NULL for the system store; free *owned. */
const char *trust(size_t *length, char **owned);

/* probe.c: writes the names of capture/codec modules to <dir>/modules.log. */
int probe_run(const char *dir, char *out, size_t max);

/* http.c */
int http_serve(const char *data_dir, int port);
void app_quit(void); /* as the panel's Quit */
/* The address other devices on the network reach this machine at; 0 when unknown. */
int lan_address(char *out, size_t max);
#endif

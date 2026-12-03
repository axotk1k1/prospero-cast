/* Shared declarations: logging, notifications, configuration. */
#ifndef APP_H
#define APP_H
#include <stddef.h>

#define APP_NAME "prospero-cast" /* the process and file name */
#define APP_TITLE "ProsperoCast"
#define APP_VERSION "1.0.0"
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
    int pad_hook;       /* the owner lets the controller shortcut write into the running game */
    char overlay_hotkey[10]; /* an id of HOTKEYS */
    int video_hook;     /* the owner lets the menu be drawn into the running game's frames */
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
struct config config_get(void);
/* Applies the members present in a JSON body and saves. Returns NULL or an error text. */
const char *config_apply(const char *json);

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

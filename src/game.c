/* What the console is running: the title of the game in the foreground, and the system
 * software version. Both only read: the process list, the game's own param.json and the
 * version the SDK reports. */
#include "app.h"
#include <ctype.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <ps5/kernel.h>

typedef struct __attribute__((packed)) app_info {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char title_id[10];
    char unknown2[0x3c];
} app_info_t;
int sceKernelGetAppInfo(pid_t pid, app_info_t *info);

#define CACHE_SECONDS 10
#define SETTLE_SECONDS 8 /* a process that started more recently is left alone while the system sets it up */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char cached[160];
static time_t cached_at;

static int game_id(const char *id) {
    if (strlen(id) != 9 || (strncmp(id, "PPSA", 4) && strncmp(id, "CUSA", 4))) return 0;
    for (int i = 4; i < 9; i++)
        if (!isdigit((unsigned char)id[i])) return 0;
    return 1;
}

/* Each process is reported once: this is how a missing game is traced. */
static int seen_logged(pid_t pid, const char *id) {
    static pid_t pids[16];
    static char ids[16][10];
    static unsigned count;
    for (unsigned i = 0; i < count && i < 16; i++)
        if (pids[i] == pid && !strcmp(ids[i], id)) return 1;
    pids[count % 16] = pid;
    snprintf(ids[count % 16], sizeof ids[0], "%s", id);
    count++;
    return 0;
}

static int running_title_id(char *out) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    char *list;
    int found = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return 0;
    size += size / 3;
    list = malloc(size);
    if (list && !sysctl(mib, 4, list, &size, NULL, 0))
        for (size_t at = 0; !found && at + sizeof(int) <= size;) {
            const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
            if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
            at += (size_t)p->ki_structsize;
            app_info_t info;
            memset(&info, 0, sizeof info);
            if (p->ki_stat == 5 /* SZOMB */ || time(NULL) - p->ki_start.tv_sec < SETTLE_SECONDS) continue;
            if (sceKernelGetAppInfo(p->ki_pid, &info)) continue;
            info.title_id[sizeof info.title_id - 1] = 0;
            if (*info.title_id && strncmp(info.title_id, "NPXS", 4) && !seen_logged(p->ki_pid, info.title_id))
                log_line("game: pid %d title id %s type %u (%s)", (int)p->ki_pid, info.title_id, info.app_type,
                         game_id(info.title_id) ? "taken" : "not a game id");
            if (game_id(info.title_id)) { memcpy(out, info.title_id, 10); found = 1; }
        }
    free(list);
    return found;
}

static int title_name(const char *id, char *out, size_t max) {
    static const char *const FOLDERS[] = {"/user/appmeta", "/system_data/priv/appmeta"};
    for (int f = 0; f < 2; f++) {
        char path[96];
        snprintf(path, sizeof path, "%s/%s/param.json", FOLDERS[f], id);
        FILE *file = fopen(path, "rb");
        if (!file) continue;
        char *text = malloc(96 * 1024);
        size_t n = text ? fread(text, 1, 96 * 1024 - 1, file) : 0;
        fclose(file);
        if (!text) return 0;
        text[n] = 0;
        char language[16] = "", key[64], name[160] = "";
        (void)json_path(text, "localizedParameters.defaultLanguage", language, sizeof language);
        snprintf(key, sizeof key, "localizedParameters.%s.titleName", *language ? language : "en-US");
        int ok = json_path(text, key, name, sizeof name) == 1 && *name;
        free(text);
        if (ok) { snprintf(out, max, "%s", name); return 1; }
    }
    return 0;
}

int game_current(char *name, size_t max) {
    if (feature_off("game")) { name[0] = 0; return 0; }
    pthread_mutex_lock(&lock);
    time_t now = time(NULL);
    if (now - cached_at >= CACHE_SECONDS || !cached_at) {
        char id[10] = "";
        cached[0] = 0;
        if (running_title_id(id) && !title_name(id, cached, sizeof cached)) snprintf(cached, sizeof cached, "%s", id);
        cached_at = now;
    }
    snprintf(name, max, "%s", cached);
    utf8_trim(name);
    int have = *cached != 0;
    pthread_mutex_unlock(&lock);
    return have;
}

void firmware_text(char *out, size_t max) {
    static char text[16]; /* asked of the kernel once: the panel polls this every second */
    pthread_mutex_lock(&lock);
    if (!*text) {
        uint32_t v = kernel_get_fw_version();
        snprintf(text, sizeof text, "%x.%02x", (v >> 24) & 0xff, (v >> 16) & 0xff);
    }
    snprintf(out, max, "%s", text);
    pthread_mutex_unlock(&lock);
}

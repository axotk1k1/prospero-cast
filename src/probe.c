/* Lists the console's capture and codec modules by file name. It deliberately loads
 * nothing: on 12.40, dlopen("libSceVideoRecording.sprx") never returned and left the whole
 * daemon unresponsive. Symbols are examined by the separate tools/capture_dump.c. */
#include "app.h"
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef __PROSPERO__
#include <ps5/kernel.h>
#endif

struct report { int fd; char *out; size_t max, len; };
static void add(struct report *r, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void add(struct report *r, const char *format, ...) {
    char line[300];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line - 1, format, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    if (r->fd >= 0 && write(r->fd, line, (size_t)n) == n) fsync(r->fd);
    if (r->len + (size_t)n < r->max) {
        memcpy(r->out + r->len, line, (size_t)n);
        r->len += (size_t)n;
        r->out[r->len] = 0;
    }
}

#ifdef __PROSPERO__
static const char *const DIRECTORIES[] = {"/system/common/lib", "/system/priv/lib", "/system_ex/common_ex/lib",
                                          "/system_ex/priv_ex/lib"};
static const char *const WORDS[] = {"Video", "Venc", "Share", "Record", "Capture", "Avcap", "Remote",
                                    "ScreenShot", "Audio", "Ajm", "Rtmp", "GameLive", "Streaming"};

static void scan(struct report *r) {
    for (size_t d = 0; d < sizeof DIRECTORIES / sizeof *DIRECTORIES; d++) {
        DIR *dir = opendir(DIRECTORIES[d]);
        add(r, "[%s]%s", DIRECTORIES[d], dir ? "" : " not readable");
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir)))
            for (size_t w = 0; w < sizeof WORDS / sizeof *WORDS; w++)
                if (strstr(e->d_name, WORDS[w])) { add(r, "  %s", e->d_name); break; }
        closedir(dir);
    }
}
#endif

int probe_run(const char *data_dir, char *out, size_t max) {
    char path[600];
    snprintf(path, sizeof path, "%s/modules.log", data_dir);
    struct report r = {open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600), out, max, 0};
    if (max) out[0] = 0;
    add(&r, APP_NAME " " APP_VERSION " module list");
#ifdef __PROSPERO__
    add(&r, "firmware 0x%08x", kernel_get_fw_version());
    scan(&r);
#else
    add(&r, "host build: there are no console libraries to examine");
#endif
    add(&r, "finished");
    if (r.fd >= 0) close(r.fd);
    return r.fd >= 0 ? 0 : -1;
}

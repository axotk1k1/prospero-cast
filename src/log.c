#include "app.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef __PROSPERO__
#include <ps5/klog.h>
#endif

#define LINES 60
#define LINE_MAX_LEN 240
#define FILE_CAP (512 * 1024)

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static char ring[LINES][LINE_MAX_LEN];
static unsigned count;
static char file_path[600];

void log_open(const char *path) {
    snprintf(file_path, sizeof file_path, "%s", path);
}

void log_line(const char *format, ...) {
    char text[LINE_MAX_LEN - 16], line[LINE_MAX_LEN];
    va_list ap;
    va_start(ap, format);
    vsnprintf(text, sizeof text, format, ap);
    va_end(ap);
    time_t now = time(NULL);
    struct tm tm;
    char stamp[12] = "--:--:--";
    if (localtime_r(&now, &tm)) strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    snprintf(line, sizeof line, "%s %s", stamp, text);

    pthread_mutex_lock(&mutex);
    memcpy(ring[count % LINES], line, sizeof line);
    count++;
    if (*file_path) {
        struct stat st;
        if (!stat(file_path, &st) && st.st_size > FILE_CAP) (void)truncate(file_path, 0);
        int fd = open(file_path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            size_t n = strlen(line);
            line[n] = '\n';
            (void)!write(fd, line, n + 1);
            line[n] = 0;
            close(fd);
        }
    }
    pthread_mutex_unlock(&mutex);
#ifdef __PROSPERO__
    /* The kernel log (klogsrv). stdout is the ELF sender's socket, which may stop being
     * read and would then block the caller. */
    klog_printf("[" APP_NAME "] %s\n", line);
#else
    printf("[" APP_NAME "] %s\n", line);
    fflush(stdout);
#endif
}

size_t log_json(char *out, size_t max) {
    size_t at = 0;
    if (max < 3) return 0;
    out[at++] = '[';
    pthread_mutex_lock(&mutex);
    unsigned first = count > 30 ? count - 30 : 0;
    for (unsigned i = first; i < count; i++) {
        char escaped[LINE_MAX_LEN * 6];
        size_t n = json_escape(escaped, sizeof escaped, ring[i % LINES]);
        if (at + n + 5 >= max) break;
        at += (size_t)snprintf(out + at, max - at, "%s\"%s\"", i == first ? "" : ",", escaped);
    }
    pthread_mutex_unlock(&mutex);
    out[at++] = ']';
    out[at] = 0;
    return at;
}

void notify(const char *ru, const char *en) {
    struct config c = config_get();
    const char *message = strcmp(c.lang, "en") ? ru : en;
    log_line("%s", message);
#ifdef __PROSPERO__
    /* Notification request ABI as used by the SDK's hello_world sample. */
    struct { char reserved[45]; char message[3075]; } request;
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    memset(&request, 0, sizeof request);
    snprintf(request.message, sizeof request.message, "%s", message);
    int result = sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
    if (result < 0) log_line("notification failed: 0x%x", (unsigned)result);
#endif
}

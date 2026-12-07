#include "app.h"
#include "youtube.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <openssl/crypto.h>
#ifdef __PROSPERO__
#include <sys/syscall.h>
#endif

#ifdef __PROSPERO__
void kernel_lock_start(void); /* kernel_lock.c: from here on, one thread at a time in kernel_* */
#endif

int main(int argc, char **argv) {
#ifdef __PROSPERO__
    kernel_lock_start(); /* first, before any thread exists */
#endif
    const char *dir = "/data/ps5-stream";
    int port = APP_PORT;
#ifdef __PROSPERO__
    (void)argc; (void)argv;
    syscall(SYS_thr_set_name, -1, APP_NAME ".elf");
#else
    dir = "build/data";
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 < argc && !strcmp(argv[i], "--data")) dir = argv[i + 1];
        else if (i + 1 < argc && !strcmp(argv[i], "--port")) port = atoi(argv[i + 1]);
        else { fprintf(stderr, "usage: %s [--data DIR] [--port N]\n", argv[0]); return 2; }
    }
#endif
    signal(SIGPIPE, SIG_IGN);
    char log_path[600];
    snprintf(log_path, sizeof log_path, "%s/stream.log", dir);
    make_parents(log_path); /* /data and /data/ps5-stream on the console */
    log_open(log_path);
    config_init(dir);
    OPENSSL_init_crypto(OPENSSL_INIT_NO_LOAD_CONFIG, NULL);
    youtube_init(dir, port);
    log_line(APP_NAME " " APP_VERSION " started");
    return http_serve(dir, port);
}

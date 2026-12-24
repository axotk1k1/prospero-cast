/* Copies the console's managed (.NET) libraries that belong to the system menu into
 * /data/ps5-stream/dll, so the Share menu's classes can be read on a computer.
 * It only reads files and writes its own copies: nothing is injected into or sent to any
 * process. Sony's libraries stay on the user's own storage: keep the copies private.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OUT "/data/ps5-stream/dll"
#define LIMIT (48u * 1024 * 1024)

static const char *const FOLDERS[] = {"/system_ex/common_ex/lib", "/system/common/lib", NULL};
static const char *const WORDS[] = {"ShellUI", "Share", "Broadcast", "PUI", "Capture", "Record", "Live", "Stream", "Sce.Vsh.Sys", NULL};
static FILE *report;

static void say(const char *format, const char *a, long b) {
    char line[400];
    snprintf(line, sizeof line, format, a, b);
    puts(line);
    if (report) { fputs(line, report); fputc('\n', report); fflush(report); fsync(fileno(report)); }
}

static int wanted(const char *name) {
    size_t n = strlen(name);
    if (n < 10 || strcmp(name + n - 9, ".dll.sprx")) return 0;
    for (int i = 0; WORDS[i]; i++)
        if (strstr(name, WORDS[i])) return 1;
    return 0;
}

static void copy(const char *from, const char *name) {
    char to[600];
    snprintf(to, sizeof to, OUT "/%s", name);
    struct stat st;
    if (stat(from, &st) || st.st_size <= 0 || (unsigned long long)st.st_size > LIMIT) { say("skipped %s (%ld)", name, (long)st.st_size); return; }
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (in < 0 || out < 0) { say("cannot open %s (%ld)", name, 0); if (in >= 0) close(in); if (out >= 0) close(out); return; }
    char buffer[65536];
    ssize_t n;
    long total = 0;
    while ((n = read(in, buffer, sizeof buffer)) > 0) {
        if (write(out, buffer, (size_t)n) != n) break;
        total += n;
    }
    close(in);
    fsync(out);
    close(out);
    say("copied %s: %ld bytes", name, total);
}

int main(void) {
    mkdir("/data/ps5-stream", 0755);
    mkdir(OUT, 0755);
    report = fopen(OUT "/report.txt", "w");
    for (int f = 0; FOLDERS[f]; f++) {
        DIR *d = opendir(FOLDERS[f]);
        if (!d) { say("cannot open folder %s (%ld)", FOLDERS[f], 0); continue; }
        struct dirent *e;
        long entries = 0;
        while ((e = readdir(d))) {
            entries++;
            if (strstr(e->d_name, ".dll")) say("seen %s%ld", e->d_name, 0);
            if (wanted(e->d_name)) {
                char from[600];
                snprintf(from, sizeof from, "%s/%s", FOLDERS[f], e->d_name);
                copy(from, e->d_name);
            }
        }
        say("folder %s has %ld entries", FOLDERS[f], entries);
        closedir(d);
    }
    say("done%s%ld", "", 0);
    if (report) fclose(report);
    return 0;
}

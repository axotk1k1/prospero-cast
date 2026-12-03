/* Stands in where a build has no DASH source (the HEVC test build). */
#include "media.h"
#include <stdio.h>
#include <string.h>

struct media *media_open(char *error, size_t max) {
    snprintf(error, max, "this build has no VP9 source");
    return NULL;
}
const char *media_name(void) { return "none"; }
int media_next(struct media *m, struct media_packet *out) { (void)m; (void)out; return -1; }
void media_restart(struct media *m) { (void)m; }
void media_status(const struct media *m, struct media_status *out) { (void)m; memset(out, 0, sizeof *out); }
const char *media_error(const struct media *m) { (void)m; return ""; }
void media_close(struct media *m) { (void)m; }

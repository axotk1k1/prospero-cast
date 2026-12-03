/* A source of already encoded VP9 video and Opus audio with their own time stamps, for
 * the DASH output. Packets come in presentation order and at the pace they are made, on
 * one timeline that never jumps: pauses of the source are closed up, and after any gap
 * the video resumes with a key frame. source_capture.c reads the console's recording
 * rings; media_file.c replays saved records in the host build. */
#ifndef MEDIA_H
#define MEDIA_H
#include <stddef.h>
#include <stdint.h>

struct media_packet {
    int audio, key;
    int64_t pts_us;
    const uint8_t *data; /* valid until the next call */
    size_t length;
};

struct media_status {
    int video, audio;        /* arriving right now */
    int width, height;       /* of the newest picture, 0 before the first */
    unsigned long long gaps; /* times pictures were missed */
    unsigned backlog;        /* most of the video ring found unread lately, percent */
    unsigned audio_backlog;  /* the same for the sound ring */
};

struct media;
struct media *media_open(char *error, size_t max);
const char *media_name(void);
/* Waits briefly at most. 1: a packet; 0: none yet; -1: the source failed for good. */
int media_next(struct media *m, struct media_packet *out);
/* Forgets what is waiting: the next packet is a key frame made from now on. */
void media_restart(struct media *m);
void media_status(const struct media *m, struct media_status *out);
const char *media_error(const struct media *m);
void media_close(struct media *m);
#endif

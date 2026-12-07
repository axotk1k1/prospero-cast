/* The owner's YouTube account: linking by OAuth (device flow, or a browser redirect) and
 * creating and ending broadcasts with DASH ingestion. Client credentials and tokens are
 * kept in <data>/youtube_auth.json, readable by the owner only; none of them is ever
 * logged or shown in the panel. */
#ifndef YOUTUBE_H
#define YOUTUBE_H
#include "app.h"
#include <stdatomic.h>

void youtube_init(const char *data_dir, int panel_port);
/* The panel's view as a JSON object. Returns its length, 0 when it does not fit. */
size_t youtube_status_json(char *out, size_t max);
int youtube_linked(void);

/* These return 0, or -1 with a reason in error. */
/* Saves a client; a different one forgets the tokens. */
int youtube_set_client(const char *id, const char *secret, char *error, size_t max);
/* Takes a client file downloaded from Google Cloud ("installed" or "web"), or a saved
 * youtube_auth.json with its tokens, which are then checked with Google. */
struct youtube_import {
    char kind[12];     /* "installed", "web" or "saved" */
    char warning[400]; /* "" or what could not be done */
    int linked;
};
int youtube_import(const char *json, struct youtube_import *out, char *error, size_t max);
const char *youtube_file(void); /* where the client and the tokens are kept */
int youtube_link_device(char *error, size_t max);   /* shows a code; polls in the background */
int youtube_link_redirect(char *error, size_t max); /* prepares the address to open */
int youtube_finish(const char *query, char *error, size_t max); /* code=…&state=… from the redirect */
void youtube_cancel(void);
/* Forgets the tokens and asks Google to revoke them. */
int youtube_unlink(char *error, size_t max);

struct youtube_live {
    char broadcast[64];
    char ingest[URL_MAX]; /* secret */
};
/* The saved stream key: asks YouTube for its ingestion type (youtube_status_json shows it),
 * or makes a new 1080p60 DASH one and saves it. The old stream stays on the account. */
int youtube_stream_check(char *error, size_t max);
int youtube_stream_new(char *error, size_t max);
/* Creates a broadcast bound to a reusable DASH stream that fits pictures of this height. */
int youtube_go_live(const char *title, const char *description, const char *privacy, int kids, int height,
                    const atomic_int *cancel, struct youtube_live *out, char *error, size_t max);
void youtube_complete(const char *broadcast); /* ends it; failures are logged */
#endif

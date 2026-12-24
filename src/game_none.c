/* The host build: no console. PS5STREAM_GAME and PS5STREAM_FIRMWARE stand in for it in tests. */
#include "app.h"
#include <stdio.h>
#include <stdlib.h>

int game_current(char *name, size_t max) {
    const char *game = getenv("PS5STREAM_GAME");
    snprintf(name, max, "%s", game ? game : "");
    utf8_trim(name);
    return game && *game;
}

void firmware_text(char *out, size_t max) {
    const char *v = getenv("PS5STREAM_FIRMWARE");
    snprintf(out, max, "%s", v && *v ? v : "host");
}

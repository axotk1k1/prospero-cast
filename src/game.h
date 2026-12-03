#ifndef GAME_H
#define GAME_H
#include <stdatomic.h>
#include <stdint.h>
#include <sys/types.h>

#define GAME_PAGE 0x4000ull
#define GAME_SLOTS 4
#define GAME_WANTED 8
#define GAME_WRITE_MAX 0x400
#define GAME_MODULES_MAX 512           /* records walked before the list is taken as broken */
#define GAME_MODULE_MAX (4ull << 30)   /* a module record claiming more is not believed */
#define GAME_MAP_ENTRIES_MAX 65536     /* entries of the game's memory map looked at */
#define GAME_SEARCH_MS 20000           /* one search gives up after this long */

/* The loader's record of a module (PS Patch System's dynlib_obj_t). */
struct game_module {
    uint64_t next, path, unknown0[2];
    uint32_t refcount, filler;
    uint64_t handle, mapbase, mapsize, textsize, database, datasize, unknown1, unknown1size, entry, unknown2,
        vaddrbase;
    uint32_t tlsindex, filler2;
    uint64_t tlsinit, tlsinitsize, tlssize, tlsoffset, tlsalign, pltgot, unknown3[6], init, fini, eh_frame_hdr,
        eh_frame_hdr_size, eh_frame, eh_frame_size;
};

int game_gone(pid_t pid);       /* 1 when it is exiting or no longer there */
pid_t game_find(pid_t but);     /* the running game other than `but`, or 0 */
int game_read(pid_t pid, uint64_t from, void *out, size_t n);
/* Writes at most GAME_WRITE_MAX bytes and reads them back. */
int game_write(pid_t pid, uint64_t to, const void *data, size_t n);
int game_module(pid_t pid, struct game_module *m); /* the game's main module, with room for a cave */
/* The record of any module loaded into the game, by its handle (0: the main one). */
int game_library(pid_t pid, uint32_t handle, struct game_module *m);
/* As game_slots, for up to GAME_WANTED values in one pass; 0 on success. Zeros are not
 * searched for. Only plain readable pages inside the module are read (no GPU-mapped or
 * executable ones), at most GAME_SEARCH_MS long; cancel (may be NULL) stops it early. */
int game_search(pid_t pid, const struct game_module *m, const uint64_t *wanted, int count,
                uint64_t slot[][GAME_SLOTS], int *found, const atomic_int *cancel);
/* Places in the module's data that hold wanted: their number (GAME_SLOTS + 1: more), or -1. */
int game_slots(pid_t pid, const struct game_module *m, uint64_t wanted, uint64_t slot[GAME_SLOTS],
               const atomic_int *cancel);
#endif

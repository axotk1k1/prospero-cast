/* Reaching into the running game: finding it, reading and writing its memory, and finding
 * the entries of its import table. A game that is exiting is not touched. */
#include "game.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/mman.h>
#include <time.h>
#include <ps5/kernel.h>

#ifndef KERN_PROC_VMMAP
#define KERN_PROC_VMMAP 32
#endif
#ifndef KERN_PROC_PID
#define KERN_PROC_PID 1
#endif
#ifndef P_WEXIT
#define P_WEXIT 0x2000
#endif
#ifndef SZOMB
#define SZOMB 5
#endif
#define DATA_MAX (256ull << 20)
#define PROC_MODULES 0x3e8
#define VMMAP_MAX (16u << 20) /* bytes of memory map description accepted */
#define GPU_ACCESS 0x30       /* the GPU read / write protection bits: video memory, not read */
#define GONE_EVERY 64         /* pages read between checks that the game still runs */

static int64_t clock_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int game_gone(pid_t pid) {
    union { struct kinfo_proc info; char raw[4096]; } u;
    size_t size = sizeof u;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    if (sysctl(mib, 4, &u, &size, NULL, 0) || size < offsetof(struct kinfo_proc, ki_stat) + 1) return 1;
    return (u.info.ki_flag & P_WEXIT) || u.info.ki_stat == SZOMB;
}

pid_t game_find(pid_t but) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    pid_t found = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return 0;
    size += size / 3;
    char *list = malloc(size);
    if (list && !sysctl(mib, 4, list, &size, NULL, 0))
        for (size_t at = 0; !found && at + sizeof(int) <= size;) {
            const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
            if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
            at += (size_t)p->ki_structsize;
            if (!strcmp(p->ki_comm, "eboot.bin") && p->ki_pid != but) found = p->ki_pid;
        }
    free(list);
    return found;
}

int game_read(pid_t pid, uint64_t from, void *out, size_t n) {
    return kernel_proc_copyout(pid, (intptr_t)from, out, n);
}
/* Writes and reads back; lifts the page protection for the moment if need be. */
int game_write(pid_t pid, uint64_t to, const void *data, size_t n) {
    uint8_t check[GAME_WRITE_MAX];
    if (n > sizeof check) return -1;
    if (kernel_proc_copyin(pid, data, (intptr_t)to, n)) {
        intptr_t page = (intptr_t)(to & ~(GAME_PAGE - 1));
        size_t span = (size_t)(((to + n + GAME_PAGE - 1) & ~(GAME_PAGE - 1)) - (uint64_t)page);
        int before = kernel_get_vmem_protection(pid, page, span);
        if (before < 0 || kernel_mprotect(pid, page, span, PROT_READ | PROT_WRITE)) return -1;
        int failed = kernel_proc_copyin(pid, data, (intptr_t)to, n);
        (void)kernel_mprotect(pid, page, span, before);
        if (failed) return -1;
    }
    return game_read(pid, to, check, n) || memcmp(check, data, n) ? -1 : 0;
}

/* A record is believed only if its numbers hang together: a page-aligned base, a size that
 * neither wraps nor is absurd. The list is walked at most GAME_MODULES_MAX steps and stops at
 * a record seen before, so a list the loader is changing cannot keep it going. */
static int sane(const struct game_module *m) {
    return m->mapbase && !(m->mapbase & 0x3fff) && m->mapsize && m->mapsize <= GAME_MODULE_MAX &&
           m->mapbase + m->mapsize > m->mapbase;
}
int game_library(pid_t pid, uint32_t handle, struct game_module *m) {
    intptr_t base = kernel_dynlib_mapbase_addr(pid, handle), process = kernel_get_proc(pid);
    uint64_t at = 0, seen[GAME_MODULES_MAX];
    if (!base || !process || kernel_copyout(process + PROC_MODULES, &at, sizeof at)) return -1;
    for (int i = 0; at && i < GAME_MODULES_MAX; i++) {
        if (at & 7) return -1;
        for (int j = 0; j < i; j++)
            if (seen[j] == at) return -1;
        seen[i] = at;
        if (kernel_copyout((intptr_t)at, m, sizeof *m)) return -1;
        if (m->mapbase == (uint64_t)base) return sane(m) ? 0 : -1;
        at = m->next;
    }
    return -1;
}

int game_module(pid_t pid, struct game_module *m) {
    return !game_library(pid, 0, m) && m->eh_frame > m->mapbase && m->eh_frame_size >= 0x10000 &&
           m->eh_frame_size < m->mapsize && m->eh_frame + m->eh_frame_size <= m->mapbase + m->mapsize ? 0 : -1;
}

/* Places in the module's data that hold wanted. Every loop has a limit: entries of the map,
 * bytes read, time spent; a page the kernel will not copy is skipped, an entry the GPU may
 * access is not read at all. */
int game_search(pid_t pid, const struct game_module *m, const uint64_t *wanted, int count,
                uint64_t slot[][GAME_SLOTS], int *found, const atomic_int *cancel) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, pid};
    size_t size = 0;
    for (int i = 0; i < count; i++) found[i] = 0;
    if (count < 1 || count > GAME_WANTED || !sane(m)) return -1;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size || size > VMMAP_MAX) return -1;
    size += size / 3;
    char *raw = malloc(size);
    uint64_t *words = malloc(GAME_PAGE);
    uint64_t searched = 0, end = m->mapbase + m->mapsize;
    int64_t until = clock_ms() + GAME_SEARCH_MS;
    int failed = 0, entries = 0;
    if (!raw || !words || sysctl(mib, 4, raw, &size, NULL, 0)) { free(raw); free(words); return -1; }
    for (size_t at = 0; !failed && at + sizeof(int) <= size && entries < GAME_MAP_ENTRIES_MAX; entries++) {
        struct kinfo_vmentry e;
        int length;
        memcpy(&length, raw + at, sizeof length);
        if (length < (int)sizeof(int) * 4 || at + (size_t)length > size) break;
        memset(&e, 0, sizeof e);
        memcpy(&e, raw + at, (size_t)length < sizeof e ? (size_t)length : sizeof e);
        at += (size_t)length;
        /* readable data inside the game's own module, nothing else */
        if ((e.kve_protection & 5) != 1 || (e.kve_protection & GPU_ACCESS)) continue;
        if (e.kve_end <= e.kve_start || e.kve_start < m->mapbase || e.kve_end > end)
            continue;
        for (uint64_t page = e.kve_start; page < e.kve_end; page += GAME_PAGE, searched += GAME_PAGE) {
            if (searched >= DATA_MAX || clock_ms() > until || (cancel && atomic_load(cancel)) ||
                (!((searched / GAME_PAGE) % GONE_EVERY) && game_gone(pid))) {
                failed = 1;
                break;
            }
            if (game_read(pid, page, words, GAME_PAGE)) continue;
            for (size_t w = 0; w < GAME_PAGE / 8; w++)
                for (int i = 0; i < count; i++)
                    if (wanted[i] && words[w] == wanted[i]) {
                        if (found[i] < GAME_SLOTS) slot[i][found[i]] = page + w * 8;
                        if (found[i] <= GAME_SLOTS) found[i]++;
                    }
        }
    }
    free(raw);
    free(words);
    return failed ? -1 : 0;
}

int game_slots(pid_t pid, const struct game_module *m, uint64_t wanted, uint64_t slot[GAME_SLOTS],
               const atomic_int *cancel) {
    uint64_t places[1][GAME_SLOTS];
    int found = 0;
    if (game_search(pid, m, &wanted, 1, places, &found, cancel)) return -1;
    for (int i = 0; i < found && i < GAME_SLOTS; i++) slot[i] = places[0][i];
    return found;
}


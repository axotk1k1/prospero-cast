/* The technique (a changed import entry in the game, and a code cave at the end of its
 * .eh_frame, whose unwind data is given up for it) is the one LPZ Framegen by Lilpez uses
 * (github.com/Lilpez/LPZ-Framegen, GPL-3.0-or-later; the cave after Kuri - LPZ and
 * illusionyy's PS Patch System). ps5-mvfg (github.com/Swordpdf/ps5-mvfg) does the same from
 * inside the game, on one title's fixed scePadReadState entry. That project knows one game's
 * addresses; here the import entries are searched for, and the layout of the loader's module
 * record is the only thing taken as given. The instructions are this project's own.
 *
 * Both ways a game reads the controller are covered: scePadReadState (one ScePadData) and
 * scePadRead (an array of them, the count returned).
 *
 * Care taken: nothing is written until a game has run for half a minute; only an entry that
 * holds exactly the function's address is changed; the cave is checked and read back; a game
 * that is exiting is left alone; the game's input is held back only while this payload keeps
 * asking, so that a payload that dies cannot freeze the controller.
 *
 * The search runs on a thread of its own. Reading another process's memory goes through the
 * kernel and can stall there (2026-12-03, pid 153: the controller thread never came back, so
 * the panel's menu button waited for ever); the controller thread now only looks at what the
 * search has reported, and says where a search that does not return got stuck. */
#include "pad_hook.h"
#include "app.h"
#include "game.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ps5/kernel.h>

#define SETTLE_MS 30000      /* a new game is left to load */
#define RETRY_MS 30000
#define SEARCH_MS 2000       /* how often a game is looked for */
#define QUIET_MS 500         /* no call this long: the game is not reading */
#define STALL_MS 30000       /* a search this old is reported, again every as long */
#define MASK_CALLS 120       /* the hold runs out after this many reads without renewal */
#define CAVE_BYTES 0x200
#define CAVE_BELOW 0x2800    /* from the end of .eh_frame: below the screen menu's cave */
#define BOX_AT 0x180
#define PAD_DATA 120         /* sizeof(ScePadData) */
#define PAD_ARRAY_MAX 64     /* scePadRead answers beyond this are not believed */
#define MAGIC 0x33444150544143u /* "CATPAD3": both functions, this cave */
/* Earlier versions: one function, a cave 0x2000 below the end, its mailbox at 0x80. */
#define OLD_CAVE_BELOW 0x2000
#define OLD_BOX_AT 0x80
#define OLD_MAGIC 0x32444150544143u   /* "CATPAD2" */
#define OLD_MAGIC_FIXED 0x31444150544143u /* "CATPAD1": instructions that knew one shortcut only */

enum { STATE, READ, ENTRIES };
static const char *const NAMES[ENTRIES] = {"scePadReadState", "scePadRead"};

/* The mailbox, at a fixed place in the cave behind the instructions. */
struct box { uint64_t magic, original; uint32_t buttons, calls, hold, shortcut; uint64_t original_read; };
struct old_box { uint64_t magic, original; uint32_t buttons, calls, hold, shortcut; };
_Static_assert(offsetof(struct box, buttons) == 16 && offsetof(struct box, calls) == 20 &&
               offsetof(struct box, hold) == 24 && offsetof(struct box, shortcut) == 28 &&
               offsetof(struct box, original_read) == 32, "the instructions' offsets");
_Static_assert(BOX_AT + sizeof(struct box) <= CAVE_BYTES && CAVE_BYTES <= GAME_WRITE_MAX, "the cave");

/* int scePadReadState(int handle, ScePadData *data): 0 on success.
 * int scePadRead(int handle, ScePadData *data, int count): entries filled, or < 0.
 * Both call the original; on success the newest entry's buttons are noted, and while hold
 * counts down, or the shortcut in the mailbox is fully down, every entry handed back becomes a
 * controller at rest (the "intercepted" bit kept, sticks centred, triggers up, no touches). */
#define BOX(field) "(pad_hook_code + 0x180 + " field ")(%rip)"
__asm__(".pushsection .rodata\n"
        ".globl pad_hook_code\n"
        ".globl pad_hook_code_read\n"
        ".globl pad_hook_code_end\n"
        ".balign 16\n"
        "pad_hook_code:\n"
        "  pushq %rbx\n"
        "  pushq %r12\n"
        "  pushq %r13\n"
        "  movq %rsi, %rbx\n"
        "  callq *" BOX("8") "\n"
        "  testl %eax, %eax\n"
        "  jne 9f\n"
        "  movl $1, %r12d\n"
        "  jmp 5f\n"
        ".balign 16\n"
        "pad_hook_code_read:\n"
        "  pushq %rbx\n"
        "  pushq %r12\n"
        "  pushq %r13\n"
        "  movq %rsi, %rbx\n"
        "  callq *" BOX("32") "\n"
        "  testl %eax, %eax\n"
        "  jle 9f\n"
        "  cmpl $64, %eax\n"
        "  ja 9f\n"
        "  movl %eax, %r12d\n"
        "5:\n"
        "  testq %rbx, %rbx\n"
        "  je 9f\n"
        "  leal -1(%r12), %ecx\n"
        "  imull $120, %ecx, %ecx\n"
        "  movl (%rbx,%rcx), %ecx\n"
        "  movl %ecx, " BOX("16") "\n"
        "  lock incl " BOX("20") "\n"
        "  cmpl $0, " BOX("24") "\n"
        "  jle 1f\n"
        "  lock decl " BOX("24") "\n"
        "  jmp 2f\n"
        "1:\n"
        "  movl %ecx, %edx\n"
        "  andl " BOX("28") ", %edx\n"
        "  cmpl " BOX("28") ", %edx\n"
        "  jne 9f\n"
        "2:\n"
        "  movq %rbx, %rdx\n"
        "  movl %r12d, %ecx\n"
        "3:\n"
        "  andl $0x80000000, (%rdx)\n"
        "  movl $0x80808080, 4(%rdx)\n"
        "  movw $0, 8(%rdx)\n"
        "  movb $0, 52(%rdx)\n"
        "  addq $120, %rdx\n"
        "  decl %ecx\n"
        "  jne 3b\n"
        "9:\n"
        "  popq %r13\n"
        "  popq %r12\n"
        "  popq %rbx\n"
        "  retq\n"
        "pad_hook_code_end:\n"
        ".popsection\n");
extern const uint8_t pad_hook_code[], pad_hook_code_read[], pad_hook_code_end[];
_Static_assert(PAD_ARRAY_MAX == 64 && PAD_DATA == 120, "the instructions' numbers");

static uint64_t entry(uint64_t cave, int which) {
    return cave + (which == READ ? (uint64_t)(pad_hook_code_read - pad_hook_code) : 0);
}

/* What the controller thread keeps about the hook in the current game. */
static struct {
    pid_t pid, refused;
    int installed, tries, slots[ENTRIES];
    uint64_t cave, original[ENTRIES], slot[ENTRIES][GAME_SLOTS];
    int64_t found_at, looked_at, moved_at, tried_at;
    uint32_t calls, hold;
} h;

/* One search-and-install, on its own thread. The controller thread starts it and, once state
 * is DONE, takes the result; nothing else is shared. */
enum { IDLE, RUNNING, DONE };
static struct {
    atomic_int state, cancel;
    _Atomic(const char *) stage;
    pid_t pid;
    uint32_t shortcut;
    int64_t started, reported;
    const char *why; /* NULL: installed (or taken over) */
    int adopted, slots[ENTRIES];
    uint64_t cave, original[ENTRIES], slot[ENTRIES][GAME_SLOTS];
} job;

static void at_stage(const char *what) { atomic_store(&job.stage, what); }

/* Gives back every entry that still leads into the cave. 1 when one could not be written. */
static int give_back(pid_t pid, uint64_t cave, const int *slots, uint64_t slot[][GAME_SLOTS], const uint64_t *original) {
    int failed = 0;
    for (int w = 0; w < ENTRIES; w++)
        for (int i = 0; i < slots[w]; i++) {
            uint64_t now = 0, ours = entry(cave, w);
            if (!game_read(pid, slot[w][i], &now, sizeof now) && now == ours)
                failed |= game_write(pid, slot[w][i], &original[w], sizeof original[w]);
        }
    return failed;
}

/* An earlier version's hook, in its own cave, gets its entries back so that this one can
 * follow; its mailbox is cleared so that this is done once. */
static void retire(pid_t pid, const struct game_module *m) {
    uint64_t cave = (m->eh_frame + m->eh_frame_size - OLD_CAVE_BELOW) & ~15ull;
    struct old_box b;
    if (game_read(pid, cave + OLD_BOX_AT, &b, sizeof b) || (b.magic != OLD_MAGIC && b.magic != OLD_MAGIC_FIXED)) return;
    uint64_t slot[GAME_SLOTS];
    int n = game_slots(pid, m, cave, slot, &job.cancel);
    if (n < 0 || n > GAME_SLOTS) {
        log_line("pad hook: an older hook is in the game; its entries could not be told apart");
        return;
    }
    for (int i = 0; i < n; i++) (void)game_write(pid, slot[i], &b.original, sizeof b.original);
    uint64_t none = 0;
    (void)game_write(pid, cave + OLD_BOX_AT, &none, sizeof none);
    log_line("pad hook: an older version's hook was taken out (%d entr%s)", n, n == 1 ? "y" : "ies");
}

/* Runs on the search thread; NULL on success. */
static const char *install(void) {
    pid_t pid = job.pid;
    uint32_t library = 0;
    uint64_t function[ENTRIES] = {0};
    at_stage("looking up libScePad");
    if (kernel_dynlib_handle(pid, "libScePad.sprx", &library)) return "the game has not loaded libScePad";
    for (int w = 0; w < ENTRIES; w++) function[w] = (uint64_t)kernel_dynlib_dlsym(pid, library, NAMES[w]);
    if (!function[STATE] && !function[READ]) return "neither scePadReadState nor scePadRead was found in the game";
    at_stage("reading the game's module record");
    struct game_module m;
    if (game_module(pid, &m)) return "the game's module record is not as expected";
    uint64_t cave = (m.eh_frame + m.eh_frame_size - CAVE_BELOW) & ~15ull;
    job.cave = cave;
    at_stage("looking for an older hook");
    retire(pid, &m);

    /* A hook this version left in place is taken over; a cave whose entries have been given
     * back is simply written again. */
    struct box b;
    int found[ENTRIES];
    if (!game_read(pid, cave + BOX_AT, &b, sizeof b) && b.magic == MAGIC) {
        at_stage("looking for this version's hook");
        uint64_t ours[ENTRIES] = {entry(cave, STATE), entry(cave, READ)};
        if (game_search(pid, &m, ours, ENTRIES, job.slot, found, &job.cancel)) return "the search was cut short";
        if ((found[STATE] || found[READ]) && found[STATE] <= GAME_SLOTS && found[READ] <= GAME_SLOTS) {
            job.slots[STATE] = found[STATE];
            job.slots[READ] = found[READ];
            job.original[STATE] = b.original;
            job.original[READ] = b.original_read;
            job.adopted = 1;
            return NULL;
        }
    }

    at_stage("searching the game's import entries");
    if (game_search(pid, &m, function, ENTRIES, job.slot, found, &job.cancel)) return "the search was cut short";
    int usable = 0;
    for (int w = 0; w < ENTRIES; w++) {
        if (!function[w]) continue;
        log_line("pad hook: %s at 0x%llx: %s (%d entr%s in pid %d)", NAMES[w], (unsigned long long)function[w],
                 found[w] > GAME_SLOTS ? "too many entries, left alone" : found[w] ? "import found" : "no import found",
                 found[w], found[w] == 1 ? "y" : "ies", (int)pid);
        job.slots[w] = found[w] <= GAME_SLOTS ? found[w] : 0;
        job.original[w] = function[w];
        usable += job.slots[w];
    }
    if (!usable) return "the game imports neither scePadReadState nor scePadRead (it may read the controller another way)";

    uint8_t image[CAVE_BYTES] = {0};
    size_t code = (size_t)(pad_hook_code_end - pad_hook_code);
    if (code > BOX_AT) return "internal: the instructions do not fit";
    memcpy(image, pad_hook_code, code);
    struct box fresh = {MAGIC, function[STATE], 0, 0, 0, job.shortcut, function[READ]};
    memcpy(image + BOX_AT, &fresh, sizeof fresh);
    intptr_t page = (intptr_t)(cave & ~(GAME_PAGE - 1));
    size_t span = (size_t)(((cave + CAVE_BYTES + GAME_PAGE - 1) & ~(GAME_PAGE - 1)) - (uint64_t)page);
    at_stage("writing the hook");
    if (atomic_load(&job.cancel)) return "given up";
    if (game_gone(pid)) return "the game is closing";
    if (kernel_mprotect(pid, page, span, PROT_READ | PROT_WRITE | PROT_EXEC) ||
        (kernel_get_vmem_protection(pid, page, span) & 7) != 7) return "the code area cannot be made writable";
    if (game_write(pid, cave, image, sizeof image)) return "the code area could not be written";
    for (int w = 0; w < ENTRIES; w++)
        for (int i = 0; i < job.slots[w]; i++) {
            uint64_t to = entry(cave, w);
            if (atomic_load(&job.cancel) || game_write(pid, job.slot[w][i], &to, sizeof to)) {
                (void)give_back(pid, cave, job.slots, job.slot, job.original);
                return atomic_load(&job.cancel) ? "given up" : "the import entry could not be written";
            }
        }
    return NULL;
}

static void *searcher(void *unused) {
    (void)unused;
    job.why = install();
    at_stage("done");
    atomic_store(&job.state, DONE);
    return NULL;
}

static int start_job(pid_t pid, uint32_t shortcut, int64_t now) {
    memset(job.slots, 0, sizeof job.slots);
    memset(job.original, 0, sizeof job.original);
    job.pid = pid;
    job.shortcut = shortcut;
    job.started = job.reported = now;
    job.adopted = 0;
    job.why = NULL;
    atomic_store(&job.cancel, 0);
    at_stage("starting");
    atomic_store(&job.state, RUNNING);
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int failed = pthread_create(&t, &attr, searcher, NULL);
    pthread_attr_destroy(&attr);
    if (failed) atomic_store(&job.state, IDLE);
    return failed;
}

/* Takes a finished search's result. 1 when a hook is now in place. */
static int collect(void) {
    if (atomic_load(&job.state) != DONE) return 0;
    atomic_store(&job.state, IDLE);
    if (atomic_load(&job.cancel) || job.pid != h.pid) {
        /* asked to stop while it ran: whatever it did is undone */
        if (!job.why && !game_gone(job.pid)) (void)give_back(job.pid, job.cave, job.slots, job.slot, job.original);
        return 0;
    }
    if (job.why) {
        log_line("pad hook: %s", job.why);
        if (h.tries >= 2) { h.refused = h.pid; h.pid = 0; } /* twice is enough */
        return 0;
    }
    h.cave = job.cave;
    memcpy(h.slots, job.slots, sizeof h.slots);
    memcpy(h.slot, job.slot, sizeof h.slot);
    memcpy(h.original, job.original, sizeof h.original);
    if (job.adopted) log_line("pad hook: taken over from an earlier copy (pid %d)", (int)h.pid);
    else {
        log_line("pad hook: installed in the game (pid %d; scePadReadState %d, scePadRead %d entr%s)", (int)h.pid,
                 h.slots[STATE], h.slots[READ], h.slots[READ] == 1 ? "y" : "ies");
        notify("ProsperoCast: комбинация геймпада включена", "ProsperoCast: controller shortcut is on");
    }
    h.installed = 1;
    h.calls = 0;
    h.hold = 0;
    h.moved_at = 0;
    return 1;
}

void pad_hook_remove(void) {
    if (atomic_load(&job.state) == RUNNING) atomic_store(&job.cancel, 1); /* it undoes what it did */
    (void)collect();
    if (h.installed && !game_gone(h.pid)) {
        uint32_t none = 0;
        (void)game_write(h.pid, h.cave + BOX_AT + offsetof(struct box, hold), &none, sizeof none);
        int failed = give_back(h.pid, h.cave, h.slots, h.slot, h.original);
        log_line("pad hook: %s", failed ? "could not be removed; it passes the controller through" : "removed");
    }
    h.installed = 0;
    h.pid = 0;
}

int pad_hook_read(int enabled, int open, uint32_t shortcut, int64_t now, uint32_t *buttons) {
    if (!enabled) {
        pad_hook_remove();
        h.refused = 0;
        h.looked_at = 0;
        return -1;
    }
    if (atomic_load(&job.state) == RUNNING) {
        if (h.pid && game_gone(h.pid)) atomic_store(&job.cancel, 1);
        if (now - job.reported >= STALL_MS) {
            job.reported = now;
            log_line("pad hook: the search in pid %d has not returned after %lld s (at: %s); the panel's menu button "
                     "still works", (int)job.pid, (long long)((now - job.started) / 1000), atomic_load(&job.stage));
        }
        return -1;
    }
    (void)collect();
    if (h.pid && game_gone(h.pid)) {
        log_line("pad hook: the game has closed");
        h.installed = 0;
        h.pid = h.refused = 0;
    }
    if (!h.pid) {
        if (h.looked_at && now - h.looked_at < SEARCH_MS) return -1;
        h.looked_at = now;
        /* a refused game is tried again once it has been replaced */
        if (h.refused && game_gone(h.refused)) h.refused = 0;
        h.pid = game_find(h.refused);
        if (!h.pid) return -1;
        h.found_at = now;
        h.tried_at = 0;
        h.tries = 0;
        log_line("pad hook: game seen (pid %d), waiting for it to load", (int)h.pid);
        return -1;
    }
    if (!h.installed) {
        if (now - h.found_at < SETTLE_MS || (h.tried_at && now - h.tried_at < RETRY_MS)) return -1;
        log_line("pad hook: checking the imports of pid %d after %lld s", (int)h.pid, (long long)((now - h.found_at) / 1000));
        h.tried_at = now;
        h.tries++;
        if (start_job(h.pid, shortcut, now)) log_line("pad hook: could not start the search");
        return -1;
    }
    struct box b;
    if (game_read(h.pid, h.cave + BOX_AT, &b, sizeof b) || b.magic != MAGIC) return -1;
    if (b.shortcut != shortcut)
        (void)game_write(h.pid, h.cave + BOX_AT + offsetof(struct box, shortcut), &shortcut, sizeof shortcut);
    uint32_t hold = open ? MASK_CALLS : 0;
    if (open || h.hold) (void)game_write(h.pid, h.cave + BOX_AT + offsetof(struct box, hold), &hold, sizeof hold);
    h.hold = hold;
    if (b.calls != h.calls) {
        if (!h.calls) log_line("pad hook: the game is reading the controller through it");
        h.calls = b.calls;
        h.moved_at = now;
    }
    if (!h.moved_at || now - h.moved_at > QUIET_MS) return -1;
    *buttons = b.buttons;
    return 0;
}

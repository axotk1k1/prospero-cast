/* Embedded SceShellUI Mono PUI overlay manager for prospero-cast.elf (PS5 FW 12.40).
 * Runs in a background thread: generates anti-aliased HUD PNG assets, injects overlay_blob
 * into SceShellUI using separate code (RWX) and data+stack (RW) mappings, installs an
 * XOTEXT-safe trampoline on MainTask.OnUpdate, and cleanly detaches/restores on exit.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "shell_overlay.h"
#include "app.h"
#include "overlay_blob.h"
#include "../tools/shell_overlay/hud_gfx.h"
#include "../tools/shell_overlay/overlay.h"
#include "../tools/shell_overlay/x86_hook.h"
#include "../tools/overlay_probe/pt.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>
#include <ps5/kernel.h>

#define PAGE 0x4000
#define BG_STACK (1024 * 1024)
#define CTX_SENTINEL 0x5043545841524753ULL
#define TRAMP_SIZE 96

struct thread_calls { intptr_t attr_init, attr_stack, create; };

extern int sceUserServiceInitialize(void *);
extern int sceUserServiceGetInitialUser(int *);
extern int sceUserServiceGetForegroundUser(int *);
extern int sceUserServiceGetLoginUserIdList(int *);

static pthread_t ov_thread;
static atomic_int ov_stopping;
static int ov_running;
static int ov_port = APP_PORT;

/* Stops any standalone ps5-overlay.elf if one was launched earlier. */
static void stop_standalone_overlays(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) || !size) return;
    size += size / 3;
    char *list = malloc(size);
    int found = 0;
    if (list && !sysctl(mib, 4, list, &size, NULL, 0)) {
        pid_t me = getpid();
        for (size_t at = 0; at + sizeof(int) <= size;) {
            const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
            if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
            at += (size_t)p->ki_structsize;
            if (p->ki_pid != me &&
                (!strncmp(p->ki_comm, "ps5-overlay", 11) || !strncmp(p->ki_tdname, "ps5-overlay", 11))) {
                log_line("overlay: stopping standalone ps5-overlay pid %d", (int)p->ki_pid);
                kill(p->ki_pid, SIGTERM);
                found++;
            }
        }
    }
    free(list);
    if (found) usleep(1500000);
}

static int get_active_user_id(void) {
    (void)sceUserServiceInitialize(NULL);
    int uid = -1, list[4] = {-1, -1, -1, -1};
    if (sceUserServiceGetForegroundUser(&uid) < 0 || uid <= 0) {
        if (sceUserServiceGetLoginUserIdList(list) == 0) {
            for (int i = 0; i < 4; i++) if (list[i] > 0) { uid = list[i]; break; }
        }
    }
    if (uid <= 0) (void)sceUserServiceGetInitialUser(&uid);
    return uid;
}

static pid_t find_shell(void) {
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
            if (!strncmp(p->ki_comm, "SceShellUI", 10) || !strncmp(p->ki_tdname, "SceShellUI", 10))
                found = p->ki_pid;
        }
    free(list);
    return found;
}

#define HOOKED_MODULE "Sce.Vsh.ShellUI.AppSystem.dll.sprx"
/* A native patch is seen by every process that has the same library loaded, and they crash
 * in it. So the hook goes in only if the target lies in SceShellUI's own module and no other
 * process has that module. Anything unclear counts as "do not patch". */
static int safe_to_patch(pid_t shell, uint64_t target, char *why, size_t why_max) {
    uint32_t handle = 0;
    if (kernel_dynlib_handle(shell, HOOKED_MODULE, &handle)) { snprintf(why, why_max, "%s not found", HOOKED_MODULE); return 0; }
    uint64_t base = (uint64_t)kernel_dynlib_mapbase_addr(shell, handle);
    if (!base || target < base || target - base > 64ull * 1024 * 1024) {
        snprintf(why, why_max, "the target %llx is outside %s", (unsigned long long)target, HOOKED_MODULE);
        return 0;
    }
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    char *list = NULL;
    int safe = 0;
    if (!sysctl(mib, 4, NULL, &size, NULL, 0) && size) {
        size += size / 3;
        list = malloc(size);
    }
    if (list && !sysctl(mib, 4, list, &size, NULL, 0)) {
        safe = 1;
        for (size_t at = 0; safe && at + sizeof(int) <= size;) {
            const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
            if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
            at += (size_t)p->ki_structsize;
            uint32_t other = 0;
            if (p->ki_pid > 0 && p->ki_pid != shell && !kernel_dynlib_handle(p->ki_pid, HOOKED_MODULE, &other)) {
                snprintf(why, why_max, "%s is also loaded by pid %d", HOOKED_MODULE, (int)p->ki_pid);
                safe = 0;
            }
        }
    } else snprintf(why, why_max, "cannot list processes");
    free(list);
    return safe;
}

static intptr_t sym(pid_t pid, const char *library, const char *name) {
    uint32_t handle = 0;
    intptr_t address = 0;
    if (library) {
        if (!kernel_dynlib_handle(pid, library, &handle)) address = kernel_dynlib_dlsym(pid, handle, name);
    } else {
        address = kernel_dynlib_dlsym(pid, 0x1, name);
        if (!address) address = kernel_dynlib_dlsym(pid, 0x2001, name);
    }
    return address;
}

static int resolve(pid_t pid, struct overlay_args *a, struct thread_calls *t) {
    int missing = 0;
#define OV_RES(name, type, parameters)                                                             \
    a->name = (type(*) parameters)sym(pid, "libmonosgen-2.0.sprx", #name);                         \
    missing += !a->name;
    OVERLAY_MONO(OV_RES)
#undef OV_RES
    a->usleep = (int (*)(unsigned))sym(pid, NULL, "usleep");
    a->clock_gettime = (int (*)(int, struct ov_timespec *))sym(pid, NULL, "clock_gettime");
    a->detach_self = (int (*)(void *))sym(pid, NULL, "scePthreadDetach");
    a->self = (void *(*)(void))sym(pid, NULL, "scePthreadSelf");
    a->sock_open = (int (*)(int, int, int))sym(pid, NULL, "socket");
    a->sock_connect = (int (*)(int, const void *, uint32_t))sym(pid, NULL, "connect");
    a->sock_send = (int64_t (*)(int, const void *, size_t, int))sym(pid, NULL, "send");
    a->sock_recv = (int64_t (*)(int, void *, size_t, int))sym(pid, NULL, "recv");
    a->sock_close = (int (*)(int))sym(pid, NULL, "close");
    a->sock_setsockopt = (int (*)(int, int, int, const void *, uint32_t))sym(pid, NULL, "setsockopt");
    t->attr_init = sym(pid, NULL, "scePthreadAttrInit");
    t->attr_stack = sym(pid, NULL, "scePthreadAttrSetstacksize");
    t->create = sym(pid, NULL, "scePthreadCreate");
    missing += !a->usleep + !a->clock_gettime + !a->detach_self + !a->self +
               !a->sock_open + !a->sock_connect + !a->sock_send + !a->sock_recv + !a->sock_close +
               !t->attr_init + !t->attr_stack + !t->create;

    /* Read-only pointers into SceShellUI's libScePad.sprx (never patches shared libraries). */
    a->pad_set_priv = (int (*)(int))sym(pid, "libScePad.sprx", "scePadSetProcessPrivilege");
    a->pad_set_intercept = (int (*)(int))sym(pid, "libScePad.sprx", "scePadSetForceIntercepted");
    a->pad_open = (int (*)(int, int, int, const void *))sym(pid, "libScePad.sprx", "scePadOpen");
    a->pad_get_handle = (int (*)(int, int, int))sym(pid, "libScePad.sprx", "scePadGetHandle");
    a->pad_read_state = (int (*)(int, void *))sym(pid, "libScePad.sprx", "scePadReadState");
    return missing;
}

static int install_hook(pid_t pid, intptr_t remote_slot, struct ov_hook_slot *slot, intptr_t tramp_addr,
                        char *why, size_t why_max) {
    if (!slot->target || !slot->hook) { snprintf(why, why_max, "target not resolved"); return -1; }
    uint8_t orig[32] = {0};
    if (kernel_proc_copyout(pid, (intptr_t)slot->target, orig, sizeof orig)) {
        snprintf(why, why_max, "cannot read the target");
        return -1;
    }
    uint8_t tramp[TRAMP_SIZE];
    size_t tramp_len = 0, n;
    memset(tramp, 0x90, sizeof tramp);
    n = x86_trampoline(orig, sizeof orig, slot->target, tramp, sizeof tramp, &tramp_len, why, why_max);
    if (!n) {
        size_t at = strlen(why);
        snprintf(why + at, why_max - at, " [%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x]",
                 orig[0], orig[1], orig[2], orig[3], orig[4], orig[5], orig[6], orig[7], orig[8], orig[9], orig[10],
                 orig[11], orig[12], orig[13]);
        return -1;
    }
    if (kernel_proc_copyin(pid, tramp, tramp_addr, tramp_len)) { snprintf(why, why_max, "cannot write the trampoline"); return -1; }
    uint64_t tramp_val = (uint64_t)tramp_addr;
    slot->trampoline = tramp_val;
    slot->orig_len = (uint32_t)n;
    memcpy(slot->orig, orig, n);
    kernel_proc_copyin(pid, &tramp_val, remote_slot + (intptr_t)offsetof(struct ov_hook_slot, trampoline), 8);
    intptr_t page = (intptr_t)slot->target & ~(intptr_t)(PAGE - 1);
    size_t span = (((intptr_t)slot->target + 12) > (page + PAGE)) ? 2 * PAGE : PAGE;
    int prot = kernel_get_vmem_protection(pid, page, span);
    if (prot <= 0 || kernel_mprotect(pid, page, span, prot | PROT_WRITE)) { snprintf(why, why_max, "cannot make the target writable"); return -1; }
    uint8_t jmp[12];
    x86_abs_jmp(jmp, slot->hook);
    if (kernel_proc_copyin(pid, jmp, (intptr_t)slot->target, sizeof jmp)) { snprintf(why, why_max, "cannot patch the target"); return -1; }
    uint32_t one = 1;
    slot->installed = 1;
    kernel_proc_copyin(pid, &one, remote_slot + (intptr_t)offsetof(struct ov_hook_slot, installed), sizeof one);
    return 0;
}

static void restore_hook(pid_t pid, const struct ov_hook_slot *slot) {
    if (!slot->installed || !slot->target || !slot->orig_len) return;
    intptr_t page = (intptr_t)slot->target & ~(intptr_t)(PAGE - 1);
    size_t span = (((intptr_t)slot->target + slot->orig_len) > (page + PAGE)) ? 2 * PAGE : PAGE;
    int prot = kernel_get_vmem_protection(pid, page, span);
    if (prot > 0) (void)kernel_mprotect(pid, page, span, prot | PROT_WRITE);
    (void)kernel_proc_copyin(pid, slot->orig, (intptr_t)slot->target, slot->orig_len);
}

static int remote_call(pid_t pid, intptr_t function, intptr_t breakpoint, intptr_t stack, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5, long *result) {
    struct reg old, now;
    if (pt_getregs(pid, &old)) return -1;
    now = old;
    now.r_rip = function;
    now.r_rsp = stack - 8;
    now.r_rdi = (long)a1;
    now.r_rsi = (long)a2;
    now.r_rdx = (long)a3;
    now.r_rcx = (long)a4;
    now.r_r8 = (long)a5;
    uint64_t back = (uint64_t)breakpoint;
    if (pt_copyin(pid, &back, (intptr_t)now.r_rsp, sizeof back)) return -1;
    if (pt_setregs(pid, &now) || pt_continue(pid, 0)) return -1;
    int outcome = -1, stopped = 0;
    for (int i = 0; i < 500; i++) {
        int status = 0;
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got < 0) break;
        if (got == pid) {
            if (!WIFSTOPPED(status)) break;
            int sig = WSTOPSIG(status);
            if (sig == SIGTRAP && !pt_getregs(pid, &now) && (intptr_t)now.r_rip == breakpoint + 1) {
                *result = (long)now.r_rax;
                outcome = 0;
                stopped = 1;
                break;
            }
            if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE) { stopped = 1; break; }
            if (pt_continue(pid, sig == SIGSTOP ? 0 : sig)) break;
            continue;
        }
        usleep(10000);
    }
    if (!stopped) { kill(pid, SIGSTOP); waitpid(pid, 0, 0); }
    if (pt_setregs(pid, &old)) return -1;
    return outcome;
}

static size_t find_ctx_offset(const uint8_t *blob, size_t len) {
    uint64_t magic = CTX_SENTINEL;
    for (size_t i = 0; i + sizeof magic <= len && i < 256; i++)
        if (!memcmp(blob + i, &magic, sizeof magic)) return i;
    return (size_t)-1;
}

static intptr_t inject_overlay(pid_t pid, const struct overlay_args *a, const struct thread_calls *t, intptr_t *tramp_base) {
    size_t ctx_off = find_ctx_offset(overlay_blob, sizeof overlay_blob);
    if (ctx_off == (size_t)-1) return 0;
    size_t code = (sizeof overlay_blob + 16 + TRAMP_SIZE + PAGE - 1) & ~(size_t)(PAGE - 1);
    size_t data = (sizeof *a + 0x1000 + PAGE - 1) & ~(size_t)(PAGE - 1);
    size_t stack = 4 * PAGE, rw_size = data + stack;
    intptr_t result = 0;

    if (pt_attach(pid)) return 0;
    intptr_t base = pt_mmap(pid, 0, code, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (base == -1 || (uintptr_t)base < 0x10000) goto out;
    if (kernel_mprotect(pid, base, code, PROT_READ | PROT_WRITE | PROT_EXEC) ||
        (kernel_get_vmem_protection(pid, base, code) & 5) != 5) goto out;

    intptr_t rw = pt_mmap(pid, 0, rw_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (rw == -1 || (uintptr_t)rw < 0x10000) goto out;
    if ((kernel_get_vmem_protection(pid, rw, rw_size) & 3) != 3) goto out;

    intptr_t args = rw, trap = base + (intptr_t)sizeof overlay_blob;
    *tramp_base = (trap + 16) & ~(intptr_t)15;
    uint8_t int3 = 0xcc;
    uint64_t args_val = (uint64_t)args;

    if (pt_copyin(pid, overlay_blob, base, sizeof overlay_blob) ||
        pt_copyin(pid, &args_val, base + (intptr_t)ctx_off, sizeof args_val) ||
        pt_copyin(pid, &int3, trap, 1) ||
        pt_copyin(pid, a, args, sizeof *a)) goto out;

    intptr_t meta = args + (intptr_t)((sizeof *a + 63) & ~(size_t)63);
    intptr_t attr = meta, thread = meta + 0x100, name = meta + 0x200;
    intptr_t top = rw + (intptr_t)rw_size - 0x100;
    uint64_t zero = 0;
    long r = -1;
    if (pt_copyin(pid, "cast-hud", name, 9) || pt_copyin(pid, &zero, attr, sizeof zero)) goto out;
    if (remote_call(pid, t->attr_init, trap, top, (uint64_t)attr, 0, 0, 0, 0, &r) || (int)r ||
        remote_call(pid, t->attr_stack, trap, top, (uint64_t)attr, BG_STACK, 0, 0, 0, &r) || (int)r ||
        remote_call(pid, t->create, trap, top, (uint64_t)thread, (uint64_t)attr, (uint64_t)base, (uint64_t)args,
                    (uint64_t)name, &r) || (int)r) goto out;
    result = args;
out:
    (void)pt_detach(pid, 0);
    return result;
}

static void *overlay_worker(void *unused) {
    (void)unused;
    stop_standalone_overlays();
    mkdir("/user/data/ps5-stream", 0755);
    if (hud_gfx_generate("/user/data/ps5-stream"))
        log_line("overlay: warning: could not generate HUD PNG assets");

    pid_t shell = find_shell();
    if (!shell) { log_line("overlay: SceShellUI not found"); return NULL; }

    struct overlay_args a;
    struct thread_calls threads = {0};
    memset(&a, 0, sizeof a);
    a.port = (uint16_t)ov_port;
    a.pad_user_id = get_active_user_id();
    a.pad_handle = -1;
    if (resolve(shell, &a, &threads)) { log_line("overlay: missing Mono/libkernel symbols in SceShellUI"); return NULL; }

    intptr_t tramp_base = 0;
    intptr_t remote = inject_overlay(shell, &a, &threads, &tramp_base);
    if (!remote) { log_line("overlay: failed to start HUD thread in SceShellUI"); return NULL; }

    struct ov_hook_slot h_upd = {0};
    int tried_upd = 0, polls = 0;
    while (!atomic_load(&ov_stopping)) {
        struct overlay_args snap;
        if (kernel_proc_copyout(shell, remote, &snap, sizeof snap)) break;
        if (snap.update_hook.requested && !tried_upd) {
            tried_upd = 1;
            h_upd = snap.update_hook;
            char why[200] = "";
            int failed = 0;
            if (safe_to_patch(shell, h_upd.target, why, sizeof why) &&
                !install_hook(shell, remote + (intptr_t)offsetof(struct overlay_args, update_hook), &h_upd, tramp_base,
                              why, sizeof why))
                log_line("overlay: SceShellUI HUD active (pid %d, detach=%s)", (int)shell, snap.ui.detach_name);
            else {
                log_line("overlay: did not hook MainTask.OnUpdate at %llx: %s",
                         (unsigned long long)h_upd.target, why);
                failed = 1;
            }
            if (failed) break; /* a menu that cannot draw must not stay and take the controller */
        }
        if (h_upd.installed && ++polls == 50) { /* five seconds on: does the hook run at all? */
            log_line("overlay: %u UI ticks in 5 s", snap.update_ticks);
            if (!snap.update_ticks) break;
        }
        if (snap.done) break;
        usleep(100000);
    }

    uint32_t one = 1;
    (void)kernel_proc_copyin(shell, &one, remote + (intptr_t)offsetof(struct overlay_args, stop_requested), sizeof one);
    for (int i = 0; i < 30; i++) {
        uint32_t done = 0;
        if (kernel_proc_copyout(shell, remote + (intptr_t)offsetof(struct overlay_args, done), &done, sizeof done) || done)
            break;
        usleep(100000);
    }
    restore_hook(shell, &h_upd);
    log_line("overlay: SceShellUI HUD unloaded cleanly");
    return NULL;
}

void shell_overlay_start(int port) {
    ov_port = port;
    atomic_store(&ov_stopping, 0);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    ov_running = !pthread_create(&ov_thread, &attr, overlay_worker, NULL);
    pthread_attr_destroy(&attr);
}

void shell_overlay_stop(void) {
    if (!ov_running) return;
    atomic_store(&ov_stopping, 1);
    pthread_join(ov_thread, NULL);
    ov_running = 0;
}

/* Loader for the ProsperoCast in-game HUD overlay inside SceShellUI (PS5 FW 12.40).
 * Injects overlay_blob into SceShellUI using separate code (RWX) and data+stack (RW)
 * mappings, installs x86-64 trampolines for PUI.Application.Update and libScePad inside
 * SceShellUI (never touching game memory), and restores all hooks cleanly on exit.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "hud_gfx.h"
#include "overlay.h"
#include "x86_hook.h"
#include "overlay_blob.h"
#include "../overlay_probe/pt.h"
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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

static FILE *journal;
static volatile sig_atomic_t got_signal;

static void on_signal(int sig) { (void)sig; got_signal = 1; }

static void say(const char *format, ...) {
    char line[320];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    printf("[ps5-overlay] %s\n", line);
    fflush(stdout);
    if (journal) {
        fprintf(journal, "%s\n", line);
        fflush(journal);
    }
}

static void notify(const char *text) {
    struct { char reserved[45]; char message[3075]; } req;
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", text);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

/* Privileged DualSense reader inside ps5-overlay.elf (never patches libScePad.sprx). */
extern int sceUserServiceInitialize(void *);
extern int sceUserServiceGetInitialUser(int *);
extern int sceUserServiceGetForegroundUser(int *);
extern int sceUserServiceGetLoginUserIdList(int *);
extern int scePadInit(void);
extern int scePadSetProcessPrivilege(int);
extern int scePadOpen(int user_id, int type, int index, const void *param);
extern int scePadGetHandle(int user_id, int type, int index);
extern int scePadReadState(int handle, void *data);

static int get_active_user_id(void) {
    (void)kernel_set_ucred_authid(getpid(), 0x4800000000010003ULL);
    (void)sceUserServiceInitialize(NULL);
    int uid = -1, list[4] = {-1, -1, -1, -1};
    if (sceUserServiceGetForegroundUser(&uid) < 0 || uid <= 0) {
        if (sceUserServiceGetLoginUserIdList(list) == 0) {
            for (int i = 0; i < 4; i++) if (list[i] > 0) { uid = list[i]; break; }
        }
    }
    if (uid <= 0) (void)sceUserServiceGetInitialUser(&uid);
    say("pad: active user uid=0x%x", (unsigned)uid);
    return uid;
}

/* Cleanly stops any older ps5-overlay.elf so it detaches its HUD and restores hooks first. */
static void stop_existing_overlays(void) {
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
                say("stopping previous overlay instance pid %d", (int)p->ki_pid);
                kill(p->ki_pid, SIGTERM);
                found++;
            }
        }
    }
    free(list);
    if (found) usleep(1500000); /* give old instance(s) time to detach widgets and restore hook */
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
            if (!strncmp(p->ki_comm, "SceShellUI", 10) || !strncmp(p->ki_tdname, "SceShellUI", 10)) {
                found = p->ki_pid;
                say("SceShellUI: pid %d (%s)", (int)found, p->ki_comm);
            }
        }
    free(list);
    return found;
}

static intptr_t symbol(pid_t pid, const char *library, const char *name) {
    uint32_t handle = 0;
    intptr_t address = 0;
    if (library) {
        if (!kernel_dynlib_handle(pid, library, &handle)) address = kernel_dynlib_dlsym(pid, handle, name);
    } else {
        address = kernel_dynlib_dlsym(pid, 0x1, name);
        if (!address) address = kernel_dynlib_dlsym(pid, 0x2001, name);
    }
    if (!address) say("  MISSING %s (%s)", name, library ? library : "libkernel");
    return address;
}

static int resolve(pid_t pid, struct overlay_args *a, struct thread_calls *t) {
    int missing = 0;
#define OV_RES(name, type, parameters)                                                             \
    a->name = (type(*) parameters)symbol(pid, "libmonosgen-2.0.sprx", #name);                      \
    missing += !a->name;
    OVERLAY_MONO(OV_RES)
#undef OV_RES
    a->usleep = (int (*)(unsigned))symbol(pid, NULL, "usleep");
    a->clock_gettime = (int (*)(int, struct ov_timespec *))symbol(pid, NULL, "clock_gettime");
    a->detach_self = (int (*)(void *))symbol(pid, NULL, "scePthreadDetach");
    a->self = (void *(*)(void))symbol(pid, NULL, "scePthreadSelf");
    a->sock_open = (int (*)(int, int, int))symbol(pid, NULL, "socket");
    a->sock_connect = (int (*)(int, const void *, uint32_t))symbol(pid, NULL, "connect");
    a->sock_send = (int64_t (*)(int, const void *, size_t, int))symbol(pid, NULL, "send");
    a->sock_recv = (int64_t (*)(int, void *, size_t, int))symbol(pid, NULL, "recv");
    a->sock_close = (int (*)(int))symbol(pid, NULL, "close");
    a->sock_setsockopt = (int (*)(int, int, int, const void *, uint32_t))symbol(pid, NULL, "setsockopt");

    t->attr_init = symbol(pid, NULL, "scePthreadAttrInit");
    t->attr_stack = symbol(pid, NULL, "scePthreadAttrSetstacksize");
    t->create = symbol(pid, NULL, "scePthreadCreate");

    missing += !a->usleep + !a->clock_gettime + !a->detach_self + !a->self +
               !a->sock_open + !a->sock_connect + !a->sock_send + !a->sock_recv + !a->sock_close +
               !t->attr_init + !t->attr_stack + !t->create;

    /* Read-only pointers to SceShellUI's libScePad.sprx (never patches any shared library). */
    a->pad_set_priv = (int (*)(int))symbol(pid, "libScePad.sprx", "scePadSetProcessPrivilege");
    a->pad_set_intercept = (int (*)(int))symbol(pid, "libScePad.sprx", "scePadSetForceIntercepted");
    a->pad_open = (int (*)(int, int, int, const void *))symbol(pid, "libScePad.sprx", "scePadOpen");
    a->pad_get_handle = (int (*)(int, int, int))symbol(pid, "libScePad.sprx", "scePadGetHandle");
    a->pad_read_state = (int (*)(int, void *))symbol(pid, "libScePad.sprx", "scePadReadState");
    return missing;
}

static int install_hook(pid_t pid, intptr_t remote_slot, struct ov_hook_slot *slot, intptr_t tramp_addr, const char *name) {
    if (!slot->target || !slot->hook) return -1;
    uint8_t orig[32] = {0};
    if (kernel_proc_copyout(pid, (intptr_t)slot->target, orig, sizeof orig)) {
        say("hook %s: cannot read target 0x%llx", name, (unsigned long long)slot->target);
        return -1;
    }
    /* Follow 7-byte libScePad thunks: xor reg, reg (31 xx); jmp rel32 (e9 xx xx xx xx). */
    if (orig[0] == 0x31 && orig[2] == 0xe9) {
        int32_t rel = 0;
        memcpy(&rel, orig + 3, 4);
        slot->target = (uint64_t)((int64_t)slot->target + 7 + (int64_t)rel);
        if (kernel_proc_copyout(pid, (intptr_t)slot->target, orig, sizeof orig)) {
            say("hook %s: cannot read thunk target 0x%llx", name, (unsigned long long)slot->target);
            return -1;
        }
    }
    uint8_t tramp[TRAMP_SIZE];
    size_t tramp_len = 0;
    char why[120] = "";
    memset(tramp, 0x90, sizeof tramp);
    size_t n = x86_trampoline(orig, sizeof orig, slot->target, tramp, sizeof tramp, &tramp_len, why, sizeof why);
    if (!n) {
        say("hook %s: cannot move the start of 0x%llx: %s", name, (unsigned long long)slot->target, why);
        say("hook %s: first bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", name,
            orig[0], orig[1], orig[2], orig[3], orig[4], orig[5], orig[6], orig[7], orig[8], orig[9], orig[10],
            orig[11], orig[12], orig[13], orig[14], orig[15]);
        return -1;
    }
    if (kernel_proc_copyin(pid, tramp, tramp_addr, tramp_len)) {
        say("hook %s: cannot write trampoline", name);
        return -1;
    }
    uint64_t tramp_val = (uint64_t)tramp_addr;
    slot->trampoline = tramp_val;
    slot->orig_len = (uint32_t)n;
    memcpy(slot->orig, orig, n);
    kernel_proc_copyin(pid, &tramp_val, remote_slot + (intptr_t)offsetof(struct ov_hook_slot, trampoline), 8);

    intptr_t page = (intptr_t)slot->target & ~(intptr_t)(PAGE - 1);
    size_t span = (((intptr_t)slot->target + 12) > (page + PAGE)) ? 2 * PAGE : PAGE;
    int prot = kernel_get_vmem_protection(pid, page, span);
    if (prot <= 0 || kernel_mprotect(pid, page, span, prot | PROT_WRITE)) {
        say("hook %s: cannot make target writable", name);
        return -1;
    }
    uint8_t jmp[12];
    x86_abs_jmp(jmp, slot->hook);
    if (kernel_proc_copyin(pid, jmp, (intptr_t)slot->target, sizeof jmp)) {
        say("hook %s: cannot patch target", name);
        return -1;
    }
    uint32_t one = 1;
    slot->installed = 1;
    kernel_proc_copyin(pid, &one, remote_slot + (intptr_t)offsetof(struct ov_hook_slot, installed), sizeof one);
    say("hook %s installed at 0x%llx (%zu bytes -> tramp 0x%llx)",
        name, (unsigned long long)slot->target, n, (unsigned long long)tramp_addr);
    return 0;
}

static void restore_hook(pid_t pid, const struct ov_hook_slot *slot, const char *name) {
    if (!slot->installed || !slot->target || !slot->orig_len) return;
    intptr_t page = (intptr_t)slot->target & ~(intptr_t)(PAGE - 1);
    size_t span = (((intptr_t)slot->target + slot->orig_len) > (page + PAGE)) ? 2 * PAGE : PAGE;
    int prot = kernel_get_vmem_protection(pid, page, span);
    if (prot > 0) (void)kernel_mprotect(pid, page, span, prot | PROT_WRITE);
    if (!kernel_proc_copyin(pid, slot->orig, (intptr_t)slot->target, slot->orig_len))
        say("hook %s restored", name);
}

static int call(pid_t pid, intptr_t function, intptr_t breakpoint, intptr_t stack, uint64_t a1, uint64_t a2,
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
            if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE) {
                say("remote call faulted (signal %d)", sig);
                stopped = 1;
                break;
            }
            if (pt_continue(pid, sig == SIGSTOP ? 0 : sig)) break;
            continue;
        }
        usleep(10000);
    }
    if (!stopped) {
        kill(pid, SIGSTOP);
        waitpid(pid, 0, 0);
    }
    if (pt_setregs(pid, &old)) return -1;
    return outcome;
}

static size_t find_ctx_offset(const uint8_t *blob, size_t len) {
    uint64_t magic = CTX_SENTINEL;
    for (size_t i = 0; i + sizeof magic <= len && i < 256; i++)
        if (!memcmp(blob + i, &magic, sizeof magic)) return i;
    return (size_t)-1;
}

/* One logged call: the raw registers, and what pointer arguments point to. A MonoString
 * (length at +16, UTF-16 from +20) and the first bytes of other objects are read here, in
 * the loader, where a bad address only makes the read fail. */
static void describe(pid_t pid, uint64_t v, char *out, size_t max) {
    out[0] = 0;
    if (v < 0x100000 || v > 0x00007fffffffffffULL) return;
    uint8_t buf[96];
    if (kernel_proc_copyout(pid, (intptr_t)v, buf, sizeof buf)) return;
    int32_t len;
    memcpy(&len, buf + 16, 4);
    if (len > 0 && len < 36) {
        char text[40];
        int ok = 1, n = 0;
        for (int i = 0; i < len && ok; i++) {
            uint16_t c = (uint16_t)(buf[20 + 2 * i] | (buf[21 + 2 * i] << 8));
            if (c < 32 || c > 126) ok = 0; else text[n++] = (char)c;
        }
        if (ok) { text[n] = 0; snprintf(out, max, " \"%s\"", text); return; }
    }
    snprintf(out, max, " ->%02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x", buf[0], buf[1], buf[2],
             buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9], buf[10], buf[11], buf[12], buf[13], buf[14], buf[15]);
}

static void show_event(pid_t pid, const struct overlay_args *snap, const struct ov_obs_event *e) {
    const char *name = e->slot < OV_OBS_SLOTS ? snap->obs_name[e->slot] : "?";
    if (e->phase) { say("OBS %s returned 0x%llx", name, (unsigned long long)e->arg[0]); return; }
    unsigned argc = e->slot < OV_OBS_SLOTS ? snap->obs_argc[e->slot] : 0;
    char line[900];
    size_t at = (size_t)snprintf(line, sizeof line, "OBS %s(%u params) regs:", name, argc);
    for (int i = 0; i < 6 && at < sizeof line - 200; i++) {
        char d[120];
        describe(pid, e->arg[i], d, sizeof d);
        at += (size_t)snprintf(line + at, sizeof line - at, " [%d]=0x%llx%s", i, (unsigned long long)e->arg[i], d);
    }
    say("%s", line);
}

static intptr_t start_overlay(pid_t pid, const struct overlay_args *a, const struct thread_calls *t, intptr_t *tramp_base) {
    size_t ctx_off = find_ctx_offset(overlay_blob, sizeof overlay_blob);
    if (ctx_off == (size_t)-1) { say("ctx sentinel not found in blob"); return 0; }

    size_t code = (sizeof overlay_blob + 16 + (3 + OV_OBS_SLOTS) * TRAMP_SIZE + PAGE - 1) & ~(size_t)(PAGE - 1);
    size_t data = (sizeof *a + 0x1000 + PAGE - 1) & ~(size_t)(PAGE - 1);
    size_t stack = 4 * PAGE, rw_size = data + stack;
    intptr_t result = 0;

    if (pt_attach(pid)) { say("cannot attach: %s", strerror(errno)); return 0; }
    intptr_t base = pt_mmap(pid, 0, code, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (base == -1 || (uintptr_t)base < 0x10000) { say("cannot map code memory"); goto out; }
    if (kernel_mprotect(pid, base, code, PROT_READ | PROT_WRITE | PROT_EXEC) ||
        (kernel_get_vmem_protection(pid, base, code) & 5) != 5) { say("cannot make code executable"); goto out; }

    intptr_t rw = pt_mmap(pid, 0, rw_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (rw == -1 || (uintptr_t)rw < 0x10000) { say("cannot map data memory"); goto out; }
    if ((kernel_get_vmem_protection(pid, rw, rw_size) & 3) != 3) { say("data memory is not writable"); goto out; }

    intptr_t args = rw;
    intptr_t trap = base + (intptr_t)sizeof overlay_blob;
    *tramp_base = (trap + 16) & ~(intptr_t)15;
    uint8_t int3 = 0xcc;
    uint64_t args_val = (uint64_t)args;

    if (pt_copyin(pid, overlay_blob, base, sizeof overlay_blob) ||
        pt_copyin(pid, &args_val, base + (intptr_t)ctx_off, sizeof args_val) ||
        pt_copyin(pid, &int3, trap, 1) ||
        pt_copyin(pid, a, args, sizeof *a)) {
        say("cannot write overlay into SceShellUI");
        goto out;
    }

    intptr_t meta = args + (intptr_t)((sizeof *a + 63) & ~(size_t)63);
    intptr_t attr = meta, thread = meta + 0x100, name = meta + 0x200;
    intptr_t top = rw + (intptr_t)rw_size - 0x100;
    uint64_t zero = 0;
    long r = -1;
    if (pt_copyin(pid, "cast-hud", name, 9) || pt_copyin(pid, &zero, attr, sizeof zero)) goto out;
    if (call(pid, t->attr_init, trap, top, (uint64_t)attr, 0, 0, 0, 0, &r) || (int)r ||
        call(pid, t->attr_stack, trap, top, (uint64_t)attr, BG_STACK, 0, 0, 0, &r) || (int)r ||
        call(pid, t->create, trap, top, (uint64_t)thread, (uint64_t)attr, (uint64_t)base, (uint64_t)args,
             (uint64_t)name, &r) || (int)r) {
        say("overlay thread could not be started: 0x%x", (unsigned)r);
        goto out;
    }
    result = args;
out:
    if (pt_detach(pid, 0)) say("detach failed: %s", strerror(errno));
    return result;
}

int main(void) {
    syscall(SYS_thr_set_name, -1, "ps5-overlay.elf");
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    mkdir("/user/data/ps5-stream", 0755);
    journal = fopen("/user/data/ps5-stream/shell_overlay.log", "w");
    say("ProsperoCast SceShellUI overlay, firmware 0x%08x", kernel_get_fw_version());
    stop_existing_overlays();
    if (hud_gfx_generate("/user/data/ps5-stream")) say("warning: could not generate HUD PNG assets");
    else say("HUD PNG assets generated in /user/data/ps5-stream");

    int active_uid = get_active_user_id();
    pid_t shell = find_shell();
    if (!shell) { say("SceShellUI not found"); return 1; }

    struct overlay_args a;
    struct thread_calls threads = {0};
    memset(&a, 0, sizeof a);
    a.port = 8083;
    a.pad_user_id = active_uid;
    a.pad_handle = -1;
    a.observe = 1; /* this is the development loader: the Share menu is watched */
    int missing = resolve(shell, &a, &threads);
    if (missing) { say("%d symbol(s) missing: aborting", missing); return 1; }

    intptr_t tramp_base = 0;
    intptr_t remote = start_overlay(shell, &a, &threads, &tramp_base);
    if (!remote) return 1;

    struct ov_hook_slot h_upd = {0}, h_obs[OV_OBS_SLOTS];
    int tried_upd = 0, notified = 0, tried_obs[OV_OBS_SLOTS] = {0};
    uint32_t obs_seen = 0;
    memset(h_obs, 0, sizeof h_obs);
    uint32_t last_stage = 0;

    while (!got_signal) {
        struct overlay_args snap;
        if (kernel_proc_copyout(shell, remote, &snap, sizeof snap)) {
            say("SceShellUI exited or became unreadable");
            break;
        }
        if (snap.stage != last_stage) {
            last_stage = snap.stage;
            say("stage=%u detach=%s update=%s pad_h=0x%x ticks=%u",
                last_stage, snap.ui.detach_name, snap.update_sig, (unsigned)snap.pad_handle, snap.update_ticks);
        }
        if (snap.update_hook.requested && !tried_upd) {
            tried_upd = 1;
            h_upd = snap.update_hook;
            install_hook(shell, remote + (intptr_t)offsetof(struct overlay_args, update_hook),
                         &h_upd, tramp_base, "PUI.Application.Update");
        }
        for (int i = 0; i < OV_OBS_SLOTS; i++)
            if (snap.obs_hook[i].requested && !tried_obs[i]) {
                tried_obs[i] = 1;
                h_obs[i] = snap.obs_hook[i];
                install_hook(shell, remote + (intptr_t)offsetof(struct overlay_args, obs_hook) +
                                        (intptr_t)(i * sizeof(struct ov_hook_slot)),
                             &h_obs[i], tramp_base + (intptr_t)((1 + i) * TRAMP_SIZE), snap.obs_name[i]);
            }
        while (obs_seen < snap.obs_count && snap.obs_count - obs_seen <= OV_OBS_LOG) {
            const struct ov_obs_event *e = &snap.obs_log[obs_seen % OV_OBS_LOG];
            if (!e->seq) break;
            show_event(shell, &snap, e);
            obs_seen++;
        }
        if (snap.obs_count - obs_seen > OV_OBS_LOG) obs_seen = snap.obs_count;
        if (snap.stage == OV_STAGE_HOOKED && !notified) {
            notified = 1;
            notify("ProsperoCast HUD active (hold L1+R1+Touchpad 2s)");
        }
        static uint32_t diag_i = 0;
        if (++diag_i == 20 || diag_i == 50) {
            say("diag: ticks=%u scene=%s open=%d vis=%d built=%d daemon=%d pad_h=0x%x icpt=%d [%s] err=%s",
                snap.update_ticks, snap.ui.scene_name,
                snap.shared.open, snap.ui.visible, snap.ui.built, snap.shared.daemon_online,
                (unsigned)snap.pad_handle, snap.pad_intercepted, snap.diag_info, snap.error);
        }
        if (snap.done) {
            snap.error[sizeof snap.error - 1] = 0;
            if (*snap.error) say("error: %s", snap.error);
            break;
        }
        usleep(100000);
    }

    if (got_signal) {
        uint32_t one = 1;
        kernel_proc_copyin(shell, &one, remote + (intptr_t)offsetof(struct overlay_args, stop_requested), sizeof one);
        for (int i = 0; i < 30; i++) {
            uint32_t done = 0;
            if (kernel_proc_copyout(shell, remote + (intptr_t)offsetof(struct overlay_args, done), &done, sizeof done) || done)
                break;
            usleep(100000);
        }
    }

    restore_hook(shell, &h_upd, "PUI.Application.Update");
    for (int i = 0; i < OV_OBS_SLOTS; i++) restore_hook(shell, &h_obs[i], "observer");
    say("overlay unloaded cleanly");
    if (journal) fclose(journal);
    return 0;
}

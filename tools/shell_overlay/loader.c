/* Loader for the ProsperoCast in-game HUD overlay inside SceShellUI (PS5 FW 12.40).
 * Injects overlay_blob into SceShellUI using separate code (RWX) and data+stack (RW)
 * mappings, installs x86-64 trampolines for PUI.Application.Update and libScePad inside
 * SceShellUI (never touching game memory), and restores all hooks cleanly on exit.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "hud_gfx.h"
#include "overlay.h"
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
#define TRAMP_SIZE 64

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

/* Minimal x86-64 instruction-length decoder for standard function prologues (14+ bytes).
 * Returns 0 if an unsupported / RIP-relative branch instruction is encountered. */
static size_t x64_insn_len(const uint8_t *p, size_t avail) {
    if (!avail) return 0;
    size_t i = 0;
    int rex = 0, op66 = 0;
    while (i < avail) {
        uint8_t b = p[i];
        if (b == 0x66) { op66 = 1; i++; }
        else if (b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x3e || b == 0x64 || b == 0x65) i++;
        else break;
    }
    if (i < avail && (p[i] & 0xf0) == 0x40) { rex = p[i++]; }
    if (i >= avail) return 0;
    uint8_t op = p[i++];
    if (op == 0x90 || (op >= 0x50 && op <= 0x5f) || op == 0xc3 || op == 0xc9) return i;
    if (op == 0x68) return i + 4 <= avail ? i + 4 : 0;
    if (op == 0x6a) return i + 1 <= avail ? i + 1 : 0;
    if (op >= 0xb8 && op <= 0xbf) {
        size_t imm = (rex & 8) ? 8 : (op66 ? 2 : 4);
        return i + imm <= avail ? i + imm : 0;
    }
    if (op == 0x0f) {
        if (i >= avail) return 0;
        uint8_t op2 = p[i++];
        if (op2 == 0x1f || op2 == 0x1e || (op2 >= 0x40 && op2 <= 0x4f) || op2 == 0xaf || op2 == 0xb6 || op2 == 0xb7) {
            if (i >= avail) return 0;
            uint8_t modrm = p[i++];
            uint8_t mod = modrm >> 6, rm = modrm & 7;
            if (mod == 0 && rm == 5) return 0; /* RIP-relative: do not relocate */
            if (mod != 3 && rm == 4) { if (i >= avail) return 0; i++; }
            if (mod == 1) i += 1;
            else if (mod == 2) i += 4;
            return i <= avail ? i : 0;
        }
        return 0;
    }
    /* Common ModRM ALU / MOV / LEA / TEST instructions */
    int has_modrm = (op == 0x89 || op == 0x8b || op == 0x8d || op == 0x85 || op == 0x83 || op == 0x81 ||
                     op == 0x31 || op == 0x33 || op == 0x39 || op == 0x3b || op == 0x29 || op == 0x2b ||
                     op == 0x01 || op == 0x03 || op == 0x09 || op == 0x0b || op == 0x21 || op == 0x23 ||
                     op == 0xc7 || op == 0xc6 || op == 0x88 || op == 0x8a || op == 0xff);
    if (!has_modrm || i >= avail) return 0;
    uint8_t modrm = p[i++];
    uint8_t mod = modrm >> 6, rm = modrm & 7;
    if (mod == 0 && rm == 5) return 0; /* RIP-relative */
    if (mod != 3 && rm == 4) {
        if (i >= avail) return 0;
        uint8_t sib = p[i++];
        if (mod == 0 && (sib & 7) == 5) i += 4;
    }
    if (mod == 1) i += 1;
    else if (mod == 2) i += 4;
    if (op == 0x83 || op == 0xc6) i += 1;
    else if (op == 0x81 || op == 0xc7) i += (op66 ? 2 : 4);
    return i <= avail ? i : 0;
}

static size_t decode_prologue(const uint8_t *code, size_t max_len) {
    size_t total = 0;
    while (total < 12 && total < max_len) {
        size_t step = x64_insn_len(code + total, max_len - total);
        if (!step) return 0;
        total += step;
    }
    return total >= 12 && total <= 28 ? total : 0;
}

/* 12-byte absolute jump using immediate operand (movabs rax, dest; jmp rax).
 * Does NOT perform a data read from RIP, so it is safe inside PS5 XOTEXT (execute-only) segments. */
static void make_abs_jmp(uint8_t out[12], uint64_t dest) {
    out[0] = 0x48; out[1] = 0xb8;
    memcpy(out + 2, &dest, 8);
    out[10] = 0xff; out[11] = 0xe0;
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
    size_t n = decode_prologue(orig, sizeof orig);
    if (!n) {
        say("hook %s: unsupported prologue at 0x%llx (%02x %02x %02x %02x)",
            name, (unsigned long long)slot->target, orig[0], orig[1], orig[2], orig[3]);
        return -1;
    }
    uint8_t tramp[TRAMP_SIZE];
    memset(tramp, 0x90, sizeof tramp);
    memcpy(tramp, orig, n);
    make_abs_jmp(tramp + n, slot->target + n);
    if (kernel_proc_copyin(pid, tramp, tramp_addr, n + 12)) {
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
    make_abs_jmp(jmp, slot->hook);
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

static intptr_t start_overlay(pid_t pid, const struct overlay_args *a, const struct thread_calls *t, intptr_t *tramp_base) {
    size_t ctx_off = find_ctx_offset(overlay_blob, sizeof overlay_blob);
    if (ctx_off == (size_t)-1) { say("ctx sentinel not found in blob"); return 0; }

    size_t code = (sizeof overlay_blob + 16 + 3 * TRAMP_SIZE + PAGE - 1) & ~(size_t)(PAGE - 1);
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
    int missing = resolve(shell, &a, &threads);
    if (missing) { say("%d symbol(s) missing: aborting", missing); return 1; }

    intptr_t tramp_base = 0;
    intptr_t remote = start_overlay(shell, &a, &threads, &tramp_base);
    if (!remote) return 1;

    struct ov_hook_slot h_upd = {0};
    int tried_upd = 0, notified = 0;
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
        if (snap.stage == OV_STAGE_HOOKED && !notified) {
            notified = 1;
            notify("ProsperoCast HUD active (hold L1+R1+Touchpad 2s)");
        }
        static uint32_t diag_i = 0;
        if (++diag_i == 20 || diag_i == 50) {
            say("diag: ticks=%u scene=%s img=%d open=%d vis=%d built=%d daemon=%d pad_h=0x%x icpt=%d [%s] err=%s",
                snap.update_ticks, snap.ui.scene_name, snap.ui.use_images,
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
    say("overlay unloaded cleanly");
    if (journal) fclose(journal);
    return 0;
}

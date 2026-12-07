/* One-shot test of the overlay route on the console: does a panel made inside SceShellUI
 * appear over a running game?
 *   built with -DCHECK_ONLY: finds SceShellUI and every function needed. Reads only.
 *   otherwise: puts box.c into SceShellUI, which shows a box for ten seconds.
 * The output goes to stdout (the loader sends it back) and to /data/ps5-stream/overlay.log.
 * A fault in SceShellUI can freeze the console's interface until a restart.
 *
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#include "box.h"
#include "box_blob.h"
#include "pt.h"
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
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
#define SECONDS 10
#define BOX_STACK (1024 * 1024) /* Mono compiles on first use: the default stack may be small */

struct thread_calls { intptr_t attr_init, attr_stack, create; };

static FILE *journal;

static void say(const char *format, ...) {
    char line[300];
    va_list ap;
    va_start(ap, format);
    vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    printf("%s\n", line);
    fflush(stdout);
    if (journal) {
        fprintf(journal, "%s\n", line);
        fflush(journal);
    }
}

static void notify(const char *text) {
    struct { char reserved[45]; char message[3075]; } request;
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    memset(&request, 0, sizeof request);
    snprintf(request.message, sizeof request.message, "%s", text);
    sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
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
    } else { /* libkernel, under either of its handles */
        address = kernel_dynlib_dlsym(pid, 0x1, name);
        if (!address) address = kernel_dynlib_dlsym(pid, 0x2001, name);
    }
    say("  %s %s", address ? "found  " : "MISSING", name);
    return address;
}

/* 0 when everything the box needs is there. */
static int resolve(pid_t pid, struct box_args *a, struct thread_calls *t) {
    int missing = 0;
#define BOX_RESOLVE(name, type, parameters)                                                        \
    a->name = (type(*) parameters)symbol(pid, "libmonosgen-2.0.sprx", #name);                      \
    missing += !a->name;
    BOX_MONO(BOX_RESOLVE)
#undef BOX_RESOLVE
    a->usleep = (int (*)(unsigned))symbol(pid, NULL, "usleep");
    a->detach_self = (int (*)(void *))symbol(pid, NULL, "scePthreadDetach");
    a->self = (void *(*)(void))symbol(pid, NULL, "scePthreadSelf");
    t->attr_init = symbol(pid, NULL, "scePthreadAttrInit");
    t->attr_stack = symbol(pid, NULL, "scePthreadAttrSetstacksize");
    t->create = symbol(pid, NULL, "scePthreadCreate");
    missing += !a->usleep + !a->detach_self + !a->self + !t->attr_init + !t->attr_stack + !t->create;
    return missing;
}

#ifndef CHECK_ONLY
/* Calls a function on the stopped thread: on a stack of its own, returning into a
 * breakpoint, so that the process is held no longer than the call takes. */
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
    for (int i = 0; i < 500; i++) { /* five seconds */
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
    if (!stopped) { /* stop it again before the registers are put back */
        kill(pid, SIGSTOP);
        waitpid(pid, 0, 0);
    }
    if (pt_setregs(pid, &old)) return -1;
    return outcome;
}

/* Maps the blob and its arguments into the process and starts a thread on it.
 * Code and data+stack are separate mappings, with code made executable first so that
 * FreeBSD does not merge their vm_map entries and kernel_mprotect only touches code. */
static intptr_t start_box(pid_t pid, const struct box_args *a, const struct thread_calls *t) {
    size_t code = (sizeof box_blob + 1 + PAGE - 1) & ~(size_t)(PAGE - 1);
    size_t data = PAGE, stack = 4 * PAGE, rw_size = data + stack;
    intptr_t result = 0;
    if (pt_attach(pid)) { say("cannot attach: %s", strerror(errno)); return 0; }
    intptr_t base = pt_mmap(pid, 0, code, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (base == -1 || (uintptr_t)base < 0x10000) { say("cannot map code memory"); goto out; }
    if (kernel_mprotect(pid, base, code, PROT_READ | PROT_WRITE | PROT_EXEC) ||
        (kernel_get_vmem_protection(pid, base, code) & 5) != 5) { say("cannot make the code executable"); goto out; }
    intptr_t rw = pt_mmap(pid, 0, rw_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (rw == -1 || (uintptr_t)rw < 0x10000) { say("cannot map data memory"); goto out; }
    if ((kernel_get_vmem_protection(pid, rw, rw_size) & 3) != 3) { say("data memory is not writable"); goto out; }
    intptr_t args = rw, trap = base + (intptr_t)sizeof box_blob;
    uint8_t int3 = 0xcc;
    if (pt_copyin(pid, box_blob, base, sizeof box_blob) || pt_copyin(pid, &int3, trap, 1) ||
        pt_copyin(pid, a, args, sizeof *a)) { say("cannot write into SceShellUI"); goto out; }
    /* attr, thread and name live in the data page, past the arguments */
    intptr_t attr = args + 0x700, thread = args + 0x800, name = args + 0x900, top = rw + (intptr_t)rw_size - 0x100;
    uint64_t zero = 0;
    long r = -1;
    if (pt_copyin(pid, "cast-box", name, 9) || pt_copyin(pid, &zero, attr, sizeof zero)) goto out;
    if (call(pid, t->attr_init, trap, top, (uint64_t)attr, 0, 0, 0, 0, &r) || (int)r ||
        call(pid, t->attr_stack, trap, top, (uint64_t)attr, BOX_STACK, 0, 0, 0, &r) || (int)r ||
        call(pid, t->create, trap, top, (uint64_t)thread, (uint64_t)attr, (uint64_t)base, (uint64_t)args,
             (uint64_t)name, &r) || (int)r) {
        say("the thread could not be started: 0x%x", (unsigned)r);
        goto out;
    }
    result = args;
out:
    if (pt_detach(pid, 0)) say("detach failed: %s", strerror(errno));
    return result;
}

/* Writes one byte of code and reads it back, as the controller hook does. 0 on success. */
static int poke(pid_t pid, intptr_t address, uint8_t byte) {
    uint8_t now = 0;
    return kernel_proc_copyin(pid, &byte, address, 1) || kernel_proc_copyout(pid, address, &now, 1) || now != byte;
}

static void follow(pid_t pid, intptr_t remote) {
    static const char *const stages[] = {"not started", "thread running", "interface assemblies found",
                                         "game scene found", "THE BOX IS ON SCREEN: look at the TV", "box removed"};
    uint8_t original = 0, ret = 0xc3;
    intptr_t check = 0;
    int protection = 0;
    uint32_t last = 0;
    struct box_args b;
    for (int i = 0; i < (SECONDS + 50) * 10; i++) {
        if (kernel_proc_copyout(pid, remote, &b, sizeof b)) { say("SceShellUI can no longer be read"); return; }
        if (b.stage != last && b.stage <= BOX_REMOVED) say("%s", stages[last = b.stage]);
        if (b.check_at && !check) {
            check = (intptr_t)b.check_at;
            intptr_t page = check & ~(intptr_t)(PAGE - 1);
            protection = kernel_get_vmem_protection(pid, page, PAGE);
            int off = protection > 0 && !kernel_proc_copyout(pid, check, &original, 1) &&
                      !kernel_mprotect(pid, page, PAGE, protection | PROT_WRITE) && !poke(pid, check, ret);
            say("UI thread check %s", off ? "switched off for the test" : "could not be switched off");
            if (!off) original = 0;
            uint32_t one = 1;
            kernel_proc_copyin(pid, &one, remote + (intptr_t)offsetof(struct box_args, check_off), sizeof one);
        }
        if (b.done) break;
        usleep(100000);
    }
    if (check && original) {
        int failed = poke(pid, check, original);
        kernel_mprotect(pid, check & ~(intptr_t)(PAGE - 1), PAGE, protection);
        say("UI thread check %s", failed ? "COULD NOT be restored (restart the console)" : "restored");
    }
    b.error[sizeof b.error - 1] = 0;
    if (!b.done) say("the code in SceShellUI did not finish");
    if (*b.error) say("reported: %s", b.error);
    say("result: %s", b.stage == BOX_REMOVED ? "the box was added and removed" : "no box");
}
#endif

int main(void) {
    signal(SIGPIPE, SIG_IGN); /* a closed connection must not end the test half way */
    mkdir("/data/ps5-stream", 0755);
    journal = fopen("/data/ps5-stream/overlay.log", "w");
    say("overlay test, firmware 0x%08x", kernel_get_fw_version());
    pid_t shell = find_shell();
    if (!shell) { say("SceShellUI not found"); return 1; }
    struct box_args a;
    struct thread_calls threads = {0};
    memset(&a, 0, sizeof a);
    a.seconds = SECONDS;
    int missing = resolve(shell, &a, &threads);
    if (missing) { say("%d function(s) missing: not going on", missing); return 1; }
#ifdef CHECK_ONLY
    say("check passed: nothing was changed");
    notify("ProsperoCast: overlay check passed");
#else
    notify("ProsperoCast: overlay test, a box should appear for 10 s");
    intptr_t remote = start_box(shell, &a, &threads);
    if (!remote) return 1;
    follow(shell, remote);
    notify("ProsperoCast: overlay test finished");
#endif
    return 0;
}

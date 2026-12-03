/* One thread at a time in the SDK's kernel memory access.
 *
 * The payload SDK reads and writes kernel memory through one pipe and one pair of sockets
 * shared by the whole process (crt kernel.c: pipe_addr, rw_pipe, rw_pair): each copy first
 * points the pipe's kernel buffer at the address, then reads or writes the pipe. Nothing
 * there is locked. Two threads copying at once re-point the pipe under each other: a read
 * then waits for ever, or a copy goes to the wrong kernel address. On 2026-12-03 the screen
 * menu's thread, the controller thread and the import search did exactly that, and the
 * whole payload, web panel included, stopped (17:55 pid 153, 18:45 pid 98).
 *
 * The link step (Makefile, -Wl,--wrap=...) routes every call of these functions from this
 * payload's sources through the wrappers below, so no source file has to remember it. The
 * lock is recursive: a caller may already hold it. */
#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>

static pthread_mutex_t lock;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static void make_lock(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&lock, &a);
    pthread_mutexattr_destroy(&a);
}
static void take(void) {
    pthread_once(&once, make_lock);
    pthread_mutex_lock(&lock);
}
static void give(void) { pthread_mutex_unlock(&lock); }

#define LOCKED(type, name, params, args)                                                                               \
    type __real_##name params;                                                                                         \
    type __wrap_##name params;                                                                                         \
    type __wrap_##name params {                                                                                        \
        take();                                                                                                        \
        type result = __real_##name args;                                                                              \
        give();                                                                                                        \
        return result;                                                                                                 \
    }

LOCKED(uint32_t, kernel_get_fw_version, (void), ())
LOCKED(int32_t, kernel_copyin, (const void *data, intptr_t kaddr, size_t n), (data, kaddr, n))
LOCKED(int32_t, kernel_copyout, (intptr_t kaddr, void *out, size_t n), (kaddr, out, n))
LOCKED(intptr_t, kernel_get_proc, (pid_t pid), (pid))
LOCKED(int, kernel_proc_copyin, (pid_t pid, const void *data, intptr_t addr, size_t n), (pid, data, addr, n))
LOCKED(int, kernel_proc_copyout, (pid_t pid, intptr_t addr, void *out, size_t n), (pid, addr, out, n))
LOCKED(int, kernel_get_vmem_protection, (pid_t pid, intptr_t addr, size_t n), (pid, addr, n))
LOCKED(int, kernel_mprotect, (pid_t pid, intptr_t addr, size_t n, int prot), (pid, addr, n, prot))
LOCKED(int, kernel_dynlib_handle, (pid_t pid, const char *name, uint32_t *handle), (pid, name, handle))
LOCKED(intptr_t, kernel_dynlib_dlsym, (pid_t pid, uint32_t handle, const char *sym), (pid, handle, sym))
LOCKED(intptr_t, kernel_dynlib_mapbase_addr, (pid_t pid, uint32_t handle), (pid, handle))

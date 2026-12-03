/* One-shot diagnostic for the capture research. In the console's own capture services it
 * records the memory map, finds which candidate modules are loaded, resolves candidate
 * symbol names and copies those modules' images (decrypted, as they sit in memory) to
 * /data/ps5-stream/dump for reverse engineering on a PC.
 * It only reads: it loads no module, calls nothing it finds, and changes no process.
 * Each step is flushed to report.txt before it is taken, so after a freeze or crash the
 * last line shows what was being read. Dumps are Sony code: keep them private. */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#ifndef KERN_PROC_VMMAP
#define KERN_PROC_VMMAP 32
#endif
#define FOLDER "/data/ps5-stream/dump"
#define PAGE 0x4000
#define MODULE_SPAN (16ULL * 1024 * 1024)
#define TOTAL_MAX (192ULL * 1024 * 1024)

/* Names as the system's memory reports show them. */
static const char *const PROCESSES[] = {"SceAvCapture", "SceRemotePlay", "SceGameLiveStre", "SceMediaCoreSer"};
static const char *const MODULES[] = {
    "libSceAvcap2.sprx", "libSceAvcap2mvr.sprx", "libSceVenc.sprx", "libSceVideoCoreInterface.sprx",
    "libSceVideoCoreServerInterface.sprx", "libSceVideoRecording.sprx", "libSceVideoRecording.native.sprx",
    "libSceGameLiveStreaming.sprx", "libSceRemoteplay.sprx", "libSceShareInternal.native.sprx",
    "libSceVideoStreamingEngine_sys.sprx", "libSceAudioSystem.sprx", "libSceAudioIn.sprx", "libSceAjm.native.sprx",
};
#define MODULE_COUNT (sizeof MODULES / sizeof *MODULES)
/* Guesses: "not found" does not prove a module lacks such a function. */
static const char *const SYMBOLS[] = {
    "sceAvcap2Initialize", "sceAvcap2Open", "sceAvcap2Start", "sceAvcap2Capture", "sceVencCreateEncoder",
    "sceVencQueryMemorySize", "sceVencEncodeFrame", "sceVencStartSequence", "sceVideoRecordingOpen",
    "sceVideoRecordingStart", "sceVideoRecordingQueryMemSize", "sceAudioInOpen", "sceAudioInInput",
};

static int report = -1;
static unsigned long long total;
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    char line[1200];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line - 1, format, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n > sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    if (write(report, line, (size_t)n) == n) fsync(report);
}
static void notify(const char *text) {
    struct { char reserved[45]; char message[3075]; } request;
    extern int sceKernelSendNotificationRequest(int, void *, size_t, int);
    memset(&request, 0, sizeof request);
    snprintf(request.message, sizeof request.message, "%s", text);
    sceKernelSendNotificationRequest(0, &request, sizeof request, 0);
}

/* sysctl result in a malloc'd buffer. */
static char *query(int what, int pid, size_t *size) {
    int mib[4] = {CTL_KERN, KERN_PROC, what, pid};
    *size = 0;
    if (sysctl(mib, 4, NULL, size, NULL, 0) || !*size) return NULL;
    *size += *size / 3;
    char *buffer = malloc(*size);
    if (buffer && sysctl(mib, 4, buffer, size, NULL, 0)) { free(buffer); return NULL; }
    return buffer;
}

/* Copies the readable parts of [base, end) of a module into one file. */
static void dump(pid_t pid, const char *process, const char *module, const char *map, size_t map_size,
                 uint64_t base, uint64_t end) {
    static unsigned char page[PAGE];
    char path[256];
    snprintf(path, sizeof path, FOLDER "/%s.%s.bin", process, module);
    int out = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (out < 0) { say("  cannot write %s", path); return; }
    unsigned long long written = 0;
    for (size_t at = 0; at + sizeof(int) <= map_size;) {
        const struct kinfo_vmentry *e = (const struct kinfo_vmentry *)(map + at);
        if (e->kve_structsize <= 0 || at + (size_t)e->kve_structsize > map_size) break;
        at += (size_t)e->kve_structsize;
        uint64_t from = e->kve_start < base ? base : e->kve_start, to = e->kve_end > end ? end : e->kve_end;
        if (from >= to) continue;
        say("  reading 0x%llx-0x%llx prot %d", (unsigned long long)from, (unsigned long long)to, e->kve_protection);
        unsigned long long start = written, failed = 0;
        for (uint64_t a = from; a < to && total < TOTAL_MAX; a += PAGE) {
            size_t n = to - a < PAGE ? (size_t)(to - a) : PAGE;
            /* The debug service first; execute-only pages may need the kernel copy. */
            if (mdbg_copyout(pid, (intptr_t)a, page, n) && kernel_proc_copyout(pid, (intptr_t)a, page, n)) {
                memset(page, 0, n);
                failed++;
            }
            if (write(out, page, n) != (ssize_t)n) { say("  write failed"); close(out); return; }
            written += n;
            total += n;
        }
        say("  segment address 0x%llx file offset 0x%llx bytes 0x%llx unreadable pages %llu",
            (unsigned long long)from, start, written - start, failed);
    }
    fsync(out);
    close(out);
    say("  %s: %llu bytes", path, written);
}

static void examine(pid_t pid, const char *process) {
    size_t size;
    char *map = query(KERN_PROC_VMMAP, pid, &size);
    say("== %s pid %d authid 0x%llx", process, (int)pid, (unsigned long long)kernel_get_ucred_authid(pid));
    if (!map) { say("memory map not readable"); return; }
    for (size_t at = 0; at + sizeof(int) <= size;) {
        const struct kinfo_vmentry *e = (const struct kinfo_vmentry *)(map + at);
        if (e->kve_structsize <= 0 || at + (size_t)e->kve_structsize > size) break;
        at += (size_t)e->kve_structsize;
        say("map 0x%llx-0x%llx prot %d %.200s", (unsigned long long)e->kve_start, (unsigned long long)e->kve_end,
            e->kve_protection, e->kve_path);
    }
    uint64_t base[MODULE_COUNT + 1] = {0};
    uint32_t handle[MODULE_COUNT + 1] = {0};
    /* The last slot is the service's own program (handle 0). */
    for (size_t i = 0; i <= MODULE_COUNT; i++) {
        if (i < MODULE_COUNT && kernel_dynlib_handle(pid, MODULES[i], &handle[i])) continue;
        base[i] = (uint64_t)kernel_dynlib_mapbase_addr(pid, handle[i]);
        if (!base[i]) continue;
        const char *name = i < MODULE_COUNT ? MODULES[i] : "program";
        say("loaded %s handle %u base 0x%llx", name, handle[i], (unsigned long long)base[i]);
        for (size_t s = 0; s < sizeof SYMBOLS / sizeof *SYMBOLS; s++) {
            intptr_t address = kernel_dynlib_dlsym(pid, handle[i], SYMBOLS[s]);
            if (address) say("  symbol %s 0x%llx (offset 0x%llx)", SYMBOLS[s], (unsigned long long)address,
                             (unsigned long long)((uint64_t)address - base[i]));
        }
    }
    for (size_t i = 0; i <= MODULE_COUNT; i++) {
        if (!base[i]) continue;
        uint64_t end = base[i] + MODULE_SPAN;
        for (size_t j = 0; j <= MODULE_COUNT; j++)
            if (base[j] > base[i] && base[j] < end) end = base[j];
        const char *name = i < MODULE_COUNT ? MODULES[i] : "program";
        say("dumping %s", name);
        dump(pid, process, name, map, size, base[i], end);
    }
    free(map);
}

int main(void) {
    mkdir("/data/ps5-stream", 0700);
    mkdir(FOLDER, 0700);
    report = open(FOLDER "/report.txt", O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (report < 0) { notify("Capture dump: cannot write to " FOLDER); return 1; }
    say("capture dump, firmware 0x%08x", kernel_get_fw_version());
    notify("Capture dump started");
    size_t size;
    char *list = query(KERN_PROC_PROC, 0, &size);
    int found = 0;
    for (size_t at = 0; list && at + sizeof(int) <= size;) {
        const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
        if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
        at += (size_t)p->ki_structsize;
        say("process %d state %d %s / %s", (int)p->ki_pid, p->ki_stat, p->ki_comm, p->ki_tdname);
    }
    for (size_t at = 0; list && at + sizeof(int) <= size;) {
        const struct kinfo_proc *p = (const struct kinfo_proc *)(list + at);
        if (p->ki_structsize <= 0 || at + (size_t)p->ki_structsize > size) break;
        at += (size_t)p->ki_structsize;
        for (size_t i = 0; i < sizeof PROCESSES / sizeof *PROCESSES; i++)
            if (strstr(p->ki_comm, PROCESSES[i]) || strstr(p->ki_tdname, PROCESSES[i])) {
                examine(p->ki_pid, PROCESSES[i]);
                found++;
                break;
            }
    }
    free(list);
    say("finished: %d services examined, %llu bytes copied", found, total);
    close(report);
    notify(found ? "Capture dump finished: " FOLDER : "Capture dump: no capture service found");
    return found ? 0 : 1;
}

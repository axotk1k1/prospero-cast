/* usage: x86_hook_sim decode FILE START LENGTH   prints the length of each instruction
 *        x86_hook_sim run                        moves a prologue with a jump and runs it */
#include "../tools/shell_overlay/x86_hook.h"
#include <stdlib.h>
#include <sys/mman.h>

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "decode")) {
        FILE *f = fopen(argv[2], "rb");
        unsigned long start = strtoul(argv[3], NULL, 0), length = strtoul(argv[4], NULL, 0);
        if (!f) return 2;
        uint8_t *code = malloc(length);
        fseek(f, (long)start, SEEK_SET);
        if (!code || fread(code, 1, length, f) != length) return 2;
        for (size_t at = 0; at < length;) {
            struct x86_insn r;
            size_t avail = length - at < 15 ? length - at : 15;
            if (!x86_decode(code + at, avail, &r)) { printf("%zu 0 %02x\n", at, code[at]); return 0; }
            printf("%zu %zu\n", at, r.len);
            at += r.len;
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "run")) {
#if defined(__x86_64__)
        /* push rbp; mov rbp,rsp; xor eax,eax; cmp eax,0; je +8; nop; mov eax,1; pop rbp; ret; mov eax,42; pop rbp; ret */
        static const uint8_t fn[] = {0x55, 0x48, 0x89, 0xe5, 0x31, 0xc0, 0x83, 0xf8, 0x00, 0x74, 0x08, 0x90,
                                     0xb8, 1, 0, 0, 0, 0x5d, 0xc3, 0xb8, 42, 0, 0, 0, 0x5d, 0xc3};
        uint8_t *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        uint8_t *b = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (a == MAP_FAILED || b == MAP_FAILED) return 2;
        memcpy(a, fn, sizeof fn);
        uint8_t tramp[160];
        size_t length = 0;
        char why[120] = "";
        size_t taken = x86_trampoline(a, sizeof fn, (uint64_t)(uintptr_t)a, tramp, sizeof tramp, &length, why, sizeof why);
        if (taken != 12) { fprintf(stderr, "taken %zu: %s\n", taken, why); return 1; }
        memcpy(b, tramp, length);
        int (*moved)(void) = (int (*)(void))(void *)b;
        int got = moved();
        if (got != 42) { fprintf(stderr, "the moved jump went wrong: %d\n", got); return 1; }
        /* a call, and an unmovable operand */
        static const uint8_t with_call[] = {0x55, 0x48, 0x89, 0xe5, 0xe8, 0x10, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
        taken = x86_trampoline(with_call, sizeof with_call, 0x1000, tramp, sizeof tramp, &length, why, sizeof why);
        if (taken != 13 && taken != 12) { fprintf(stderr, "call: taken %zu %s\n", taken, why); return 1; }
        uint64_t target = 0x1000 + 4 + 5 + 0x10;
        if (memcmp(tramp + 4 + 8, &target, 8)) { fprintf(stderr, "call target wrong\n"); return 1; }
        /* push rbp; mov rbp,rsp; cmp byte [rip+X], 0; je +3; mov eax,7; ret: the flag byte lives in the data after the code */
        uint8_t *area = a + 2048; /* within reach of a 32-bit displacement */
        uint8_t *fn2 = a;
        uint8_t code2[] = {0x55, 0x48, 0x89, 0xe5, 0x80, 0x3d, 0, 0, 0, 0, 0, 0x74, 0x07, 0xb8, 7, 0, 0, 0, 0x5d, 0xc3, 0xb8, 9, 0, 0, 0, 0x5d, 0xc3};
        int32_t d2 = (int32_t)((intptr_t)&area[0] - ((intptr_t)fn2 + 11));
        memcpy(code2 + 6, &d2, 4);
        memcpy(fn2, code2, sizeof code2);
        taken = x86_trampoline(fn2, sizeof code2, (uint64_t)(uintptr_t)fn2, tramp, sizeof tramp, &length, why, sizeof why);
        if (taken < 12) { fprintf(stderr, "rip: taken %zu: %s\n", taken, why); return 1; }
        memcpy(b, tramp, length);
        area[0] = 0;
        int zero = moved();
        area[0] = 1;
        int one = moved();
        if (zero != 9 || one != 7) { fprintf(stderr, "rip operand: %d %d\n", zero, one); return 1; }
        puts("ok");
#else
        puts("ok (not x86-64)");
#endif
        return 0;
    }
    return 2;
}

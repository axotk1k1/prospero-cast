/* What a hook on a function of SceShellUI needs: the lengths of x86-64 instructions, and a
 * trampoline holding the first instructions of the function, moved to another address.
 * Header only, shared by the loader and prospero-cast.elf; plain C that also builds on a host.
 * Copyright (C) 2026 ProsperoCast. GPL-3.0-or-later. */
#ifndef X86_HOOK_H
#define X86_HOOK_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct x86_insn {
    size_t len;
    uint8_t op;          /* the opcode byte after the prefixes (of the 0F page, the second) */
    int rip;             /* the memory operand is relative to the next instruction */
    int branch;          /* 1 call rel32, 2 jmp, 3 jcc */
    int cond;            /* jcc: the condition 0-15 */
    int loop;            /* loop, jrcxz: no 32-bit form, not moved */
    size_t rel_at, rel_size;
    size_t rex_at;       /* where the REX byte is, or would go: after the legacy prefixes */
    size_t modrm_at;     /* the ModRM byte, when there is one */
    int vex;
};

/* Decodes one instruction (no EVEX). 0 when it is not understood or does not fit in avail. */
static int x86_decode(const uint8_t *p, size_t avail, struct x86_insn *r) {
    memset(r, 0, sizeof *r);
    size_t i = 0, imm = 0;
    int rex = 0, op66 = 0, addr67 = 0, modrm = 0, page = 0;
    for (;;) {
        if (i >= avail || i > 14) return 0;
        uint8_t b = p[i];
        if (b == 0x66) op66 = 1;
        else if (b == 0x67) addr67 = 1;
        else if (b != 0xf2 && b != 0xf3 && b != 0xf0 && b != 0x2e && b != 0x36 && b != 0x3e && b != 0x26 &&
                 b != 0x64 && b != 0x65)
            break;
        i++;
    }
    r->rex_at = i;
    if ((p[i] & 0xf0) == 0x40) rex = p[i++];
    if (i >= avail) return 0;
    uint8_t op = p[i++];
    r->op = op;
    if (op == 0xc5 || op == 0xc4) { /* VEX */
        r->vex = 1;
        if (i + (op == 0xc4 ? 2 : 1) >= avail) return 0;
        page = op == 0xc4 ? p[i] & 0x1f : 1;
        i += op == 0xc4 ? 2 : 1;
        op = p[i++];
        r->op = op;
        modrm = 1;
        if (page == 3 || (page == 1 && ((op >= 0x70 && op <= 0x73) || (op >= 0xc2 && op <= 0xc6)))) imm = 1;
    } else if (op == 0x0f) {
        if (i >= avail) return 0;
        op = p[i++];
        r->op = op;
        page = 1;
        if (op == 0x38 || op == 0x3a) {
            if (i >= avail) return 0;
            i++;
            modrm = 1;
            imm = op == 0x3a;
        } else if (op >= 0x80 && op <= 0x8f) {
            r->branch = 3; r->cond = op & 15; r->rel_size = 4;
        } else if (op == 0x05 || op == 0x06 || op == 0x07 || op == 0x08 || op == 0x09 || op == 0x0b || op == 0x0e ||
                   (op >= 0x30 && op <= 0x37) || op == 0x77 || op == 0xa0 || op == 0xa1 || op == 0xa2 ||
                   op == 0xa8 || op == 0xa9 || op == 0xaa || (op >= 0xc8 && op <= 0xcf)) {
            /* no operands */
        } else {
            modrm = 1;
            imm = (op >= 0x70 && op <= 0x73) || op == 0xa4 || op == 0xac || op == 0xba || op == 0x0f ||
                  (op >= 0xc2 && op <= 0xc6);
        }
    } else if (op < 0x40) {
        if ((op & 7) < 4) modrm = 1;
        else if ((op & 7) == 4) imm = 1;
        else if ((op & 7) == 5) imm = op66 ? 2 : 4;
        else return 0;
    } else if (op >= 0x50 && op <= 0x5f) {
    } else if (op == 0x63 || (op >= 0x84 && op <= 0x8f) || (op >= 0xd0 && op <= 0xd3) || (op >= 0xd8 && op <= 0xdf) ||
               op == 0xfe || op == 0xff) {
        modrm = 1;
    } else if (op == 0x68) imm = op66 ? 2 : 4;
    else if (op == 0x69) { modrm = 1; imm = op66 ? 2 : 4; }
    else if (op == 0x6a) imm = 1;
    else if (op == 0x6b || op == 0x80 || op == 0x83 || op == 0xc0 || op == 0xc1 || op == 0xc6) { modrm = 1; imm = 1; }
    else if (op >= 0x6c && op <= 0x6f) {}
    else if (op >= 0x70 && op <= 0x7f) { r->branch = 3; r->cond = op & 15; r->rel_size = 1; }
    else if (op == 0x81 || op == 0xc7) { modrm = 1; imm = op66 ? 2 : 4; }
    else if ((op >= 0x90 && op <= 0x99) || (op >= 0x9b && op <= 0x9f) || (op >= 0xa4 && op <= 0xa7) ||
             (op >= 0xaa && op <= 0xaf) || op == 0xc3 || op == 0xc9 || op == 0xcb || op == 0xcc || op == 0xcf ||
             (op >= 0xec && op <= 0xef) || op == 0xf1 || op == 0xf4 || op == 0xf5 || (op >= 0xf8 && op <= 0xfd)) {}
    else if (op >= 0xa0 && op <= 0xa3) imm = addr67 ? 4 : 8;
    else if (op == 0xa8 || (op >= 0xb0 && op <= 0xb7) || op == 0xcd || op == 0xe4 || op == 0xe5 || op == 0xe6 ||
             op == 0xe7) imm = 1;
    else if (op == 0xa9) imm = op66 ? 2 : 4;
    else if (op >= 0xb8 && op <= 0xbf) imm = (rex & 8) ? 8 : op66 ? 2 : 4;
    else if (op == 0xc2 || op == 0xca) imm = 2;
    else if (op == 0xc8) imm = 3;
    else if (op >= 0xe0 && op <= 0xe3) { r->loop = 1; r->rel_size = 1; }
    else if (op == 0xe8) { r->branch = 1; r->rel_size = 4; }
    else if (op == 0xe9) { r->branch = 2; r->rel_size = 4; }
    else if (op == 0xeb) { r->branch = 2; r->rel_size = 1; }
    else if (op == 0xf6 || op == 0xf7) {
        if (i >= avail) return 0;
        modrm = 1;
        if (((p[i] >> 3) & 7) < 2) imm = op == 0xf6 ? 1 : op66 ? 2 : 4;
    } else return 0;

    if (modrm) {
        if (i >= avail) return 0;
        r->modrm_at = i;
        uint8_t m = p[i++], mod = m >> 6, rm = m & 7;
        if (mod != 3 && rm == 4) {
            if (i >= avail) return 0;
            uint8_t sib = p[i++];
            if (mod == 0 && (sib & 7) == 5) i += 4;
        }
        if (mod == 0 && rm == 5) { r->rip = 1; i += 4; }
        else if (mod == 1) i += 1;
        else if (mod == 2) i += 4;
    }
    i += imm + r->rel_size;
    if (i > avail || i > 15) return 0;
    r->len = i;
    r->rel_at = i - r->rel_size;
    return 1;
}

/* 12 bytes: movabs rax, dest; jmp rax. No data is read from the code, which is what XOTEXT needs. */
static void x86_abs_jmp(uint8_t out[12], uint64_t dest) {
    out[0] = 0x48; out[1] = 0xb8;
    memcpy(out + 2, &dest, 8);
    out[10] = 0xff; out[11] = 0xe0;
}

#define X86_STOLEN_MAX 28
/* Builds, in out, the instructions of the function at address `at` (bytes in code) that a
 * 12-byte jump will overwrite, followed by a jump to the rest of the function. Calls and
 * jumps by displacement are moved by turning them into absolute ones. Returns the number of
 * bytes of the function taken (0 on failure, and why says what was not understood). */
static size_t x86_trampoline(const uint8_t *code, size_t avail, uint64_t at, uint8_t *out, size_t out_max,
                             size_t *out_len, char *why, size_t why_max) {
    size_t taken = 0, n = 0;
    while (taken < 12) {
        struct x86_insn r;
        if (!x86_decode(code + taken, avail - taken, &r) || r.len > avail - taken) {
            snprintf(why, why_max, "instruction not understood at +%zu: %02x %02x %02x %02x %02x %02x", taken,
                     code[taken], taken + 1 < avail ? code[taken + 1] : 0, taken + 2 < avail ? code[taken + 2] : 0,
                     taken + 3 < avail ? code[taken + 3] : 0, taken + 4 < avail ? code[taken + 4] : 0,
                     taken + 5 < avail ? code[taken + 5] : 0);
            return 0;
        }
        if (r.loop || r.branch == 2 || (r.rip && (r.vex || r.branch))) {
            snprintf(why, why_max, "%s at +%zu cannot be moved", r.rip ? "a RIP-relative operand" : r.loop ? "a loop" : "a jump", taken);
            return 0;
        }
        if (n + 48 + 12 > out_max || taken + r.len > X86_STOLEN_MAX) { snprintf(why, why_max, "prologue too long"); return 0; }
        if (r.branch) {
            int32_t d = 0;
            if (r.rel_size == 1) d = (int8_t)code[taken + r.rel_at];
            else memcpy(&d, code + taken + r.rel_at, 4);
            uint64_t target = at + taken + r.len + (uint64_t)(int64_t)d;
            if (r.branch == 1) { /* call [rip+2]; jmp +8; .quad target */
                static const uint8_t head[] = {0xff, 0x15, 2, 0, 0, 0, 0xeb, 8};
                memcpy(out + n, head, sizeof head);
                n += sizeof head;
            } else { /* the opposite condition jumps over: jmp [rip+0]; .quad target */
                static const uint8_t head[] = {0xff, 0x25, 0, 0, 0, 0};
                out[n++] = (uint8_t)(0x70 | (r.cond ^ 1));
                out[n++] = 14;
                memcpy(out + n, head, sizeof head);
                n += sizeof head;
            }
            memcpy(out + n, &target, 8);
            n += 8;
        } else if (r.rip) {
            /* The operand is addressed through r11 instead, which is saved around the
             * instruction without touching the flags it sets:
             *   push r11; movabs r11, address; <instruction with [r11]>; mov r11, [rsp]; lea rsp, [rsp+8] */
            static const uint8_t push[] = {0x41, 0x53, 0x49, 0xbb}, pop[] = {0x4c, 0x8b, 0x1c, 0x24, 0x48, 0x8d, 0x64, 0x24, 0x08};
            const uint8_t *c = code + taken;
            int32_t disp;
            memcpy(&disp, c + r.modrm_at + 1, 4);
            uint64_t address = at + taken + r.len + (uint64_t)(int64_t)disp;
            if (n + sizeof push + 8 + r.len + sizeof pop + 12 > out_max) { snprintf(why, why_max, "prologue too long"); return 0; }
            memcpy(out + n, push, sizeof push);
            n += sizeof push;
            memcpy(out + n, &address, 8);
            n += 8;
            int had_rex = (c[r.rex_at] & 0xf0) == 0x40;
            memcpy(out + n, c, r.rex_at);
            n += r.rex_at;
            out[n++] = had_rex ? (uint8_t)(c[r.rex_at] | 1) : 0x41;
            size_t from = r.rex_at + (had_rex ? 1 : 0);
            memcpy(out + n, c + from, r.modrm_at - from);
            n += r.modrm_at - from;
            out[n++] = (uint8_t)((c[r.modrm_at] & 0x38) | 3); /* mod 00, rm 011 + REX.B: [r11] */
            size_t tail = r.len - (r.modrm_at + 5);          /* what follows the displacement */
            memcpy(out + n, c + r.modrm_at + 5, tail);
            n += tail;
            memcpy(out + n, pop, sizeof pop);
            n += sizeof pop;
        } else {
            memcpy(out + n, code + taken, r.len);
            n += r.len;
        }
        taken += r.len;
    }
    x86_abs_jmp(out + n, at + taken);
    *out_len = n + 12;
    return taken;
}
#endif

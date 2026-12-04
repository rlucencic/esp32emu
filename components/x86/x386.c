/*
 * x86 core: the 80386 (see include/x86.h), an engine of its own beside
 * x86.c's 8088/8086/286 run loops, which stay as they were.
 *
 * Each instruction has an operand size and an address size of 16 or 32 bits
 * (the code segment's D bit, flipped by 66h and 67h); registers are 32 bits
 * (x86_t's r.d[], the 16- and 8-bit views over them), EIP and EFLAGS too.
 * The arithmetic flags are lazy as in x86.c, in 8, 16 or 32 bits, with the
 * carry worked out from the operands and the result (there's no 33rd bit):
 * lf_op is LF3(kind, width). Memory goes through the segments' direct
 * windows as on the 286, their limits 32 bits wide.
 *
 * Real mode as the 386 has it: segment limits checked (0-FFFF unless
 * something set others: "unreal" segments), IOPL and NT writable in FLAGS,
 * FS and GS, the 66h/67h forms of every instruction, the new instructions
 * (MOVZX, MOVSX, SETcc, BT*, BSF, BSR, SHLD, SHRD, IMUL r,r/m, Jcc rel16/32,
 * LSS/LFS/LGS, CWDE, CDQ, PUSHAD/POPAD, JECXZ), MOV to and from CR0/2/3,
 * DR0-7, TR6/7, instructions up to 15 bytes, #UD for what the 386 doesn't
 * have (the 286's LOADALL among them). Checked by SingleStepTests' 80386
 * suite (test/: ssts -m 386).
 */
#include <string.h>
#include "x86.h"
#include "x87.h"
#include "x386.h"
#include "emudbg.h"

#if X86_HAS_386

#define LIKELY(x)       __builtin_expect(!!(x), 1)
#define UNLIKELY(x)     __builtin_expect(!!(x), 0)
#define INLINE          inline __attribute__((always_inline))
#define NOINLINE        __attribute__((noinline))
#define NORETURN        __attribute__((noreturn))

enum { ES = X86_ES, CS = X86_CS, SS = X86_SS, DS = X86_DS, FS = X86_FS, GS = X86_GS };

/* Registers: r.d[] the 32-bit ones, R16 and R8 their lower parts */
#define R32(i)  (c->r.d[i])
#define R16(i)  (c->r.w[(i) << 1])
#define R8(i)   (c->r.b[(((i) & 3) << 2) | ((i) >> 2)])
#define EAX     R32(0)
#define ECX     R32(1)
#define EDX     R32(2)
#define EBX     R32(3)
#define ESP     R32(4)
#define EBP     R32(5)
#define ESI     R32(6)
#define EDI     R32(7)
#define AX      R16(0)
#define CX      R16(1)
#define DX      R16(2)
#define SP      R16(4)
#define AL      c->r.b[0]
#define AH      c->r.b[1]

#define CF      X86_CF
#define PF      X86_PF
#define AF      X86_AF
#define ZF      X86_ZF
#define SF      X86_SF
#define TF      X86_TF
#define IF      X86_IF
#define DF      X86_DF
#define OF      X86_OF
#define ARITH   (CF | PF | AF | ZF | SF | OF)

#define PE(c)   ((c)->cr0 & X86_CR0_PE)

/* ---- Widths ----
 * w: 0 bytes, 1 words, 2 doublewords
 */
static const uint32_t wmask[3] = { 0xFF, 0xFFFF, 0xFFFFFFFF };
static const uint32_t wsign[3] = { 0x80, 0x8000, 0x80000000 };

/* ---- Lazy flags ---- */

enum { K_NONE, K_ADD, K_SUB, K_LOG, K_INC, K_DEC };
#define LF3(k, w)   ((uint8_t)(((k) << 2) | (w)))
#define LF_KIND(op) ((op) >> 2)
#define LF_W(op)    ((op) & 3)

static inline bool parity_even(uint32_t v)
{
    v &= 0xFF;
    v ^= v >> 4;
    return !((0x6996 >> (v & 0xF)) & 1);
}

static INLINE bool get_cf(const x86_t *c)
{
    const uint32_t a = c->lf_a, b = c->lf_b, r = c->lf_res, s = wsign[LF_W(c->lf_op)];
    switch (LF_KIND(c->lf_op)) {
    case K_ADD: return (((a & b) | ((a | b) & ~r)) & s) != 0;
    case K_SUB: return (((~a & b) | ((~a | b) & r)) & s) != 0;
    case K_LOG: return false;
    default: return (c->eflags & CF) != 0;
    }
}

static INLINE bool get_zf(const x86_t *c)
{
    return c->lf_op ? (c->lf_res & wmask[LF_W(c->lf_op)]) == 0 : (c->eflags & ZF) != 0;
}

static INLINE bool get_sf(const x86_t *c)
{
    return c->lf_op ? (c->lf_res & wsign[LF_W(c->lf_op)]) != 0 : (c->eflags & SF) != 0;
}

static INLINE bool get_pf(const x86_t *c)
{
    return c->lf_op ? parity_even(c->lf_res) : (c->eflags & PF) != 0;
}

static INLINE bool get_of(const x86_t *c)
{
    const uint32_t a = c->lf_a, b = c->lf_b, r = c->lf_res;
    const int w = LF_W(c->lf_op);
    const uint32_t s = wsign[w];
    switch (LF_KIND(c->lf_op)) {
    case K_ADD: return ((a ^ r) & (b ^ r) & s) != 0;
    case K_SUB: return ((a ^ b) & (a ^ r) & s) != 0;
    case K_LOG: return false;
    case K_INC: return (r & wmask[w]) == s;
    case K_DEC: return (r & wmask[w]) == s - 1;
    default: return (c->eflags & OF) != 0;
    }
}

static INLINE bool get_af(const x86_t *c)
{
    switch (LF_KIND(c->lf_op)) {
    case K_NONE: return (c->eflags & AF) != 0;
    case K_LOG: return false;
    default: return ((c->lf_a ^ c->lf_b ^ c->lf_res) & 0x10) != 0;
    }
}

static uint32_t arith_flags(const x86_t *c)
{
    if (c->lf_op == 0) {
        return c->eflags & ARITH;
    }
    return (get_cf(c) ? CF : 0) | (get_pf(c) ? PF : 0) | (get_af(c) ? AF : 0) |
           (get_zf(c) ? ZF : 0) | (get_sf(c) ? SF : 0) | (get_of(c) ? OF : 0);
}

static void materialize(x86_t *c)
{
    if (c->lf_op) {
        c->eflags = (c->eflags & ~ARITH) | arith_flags(c);
        c->lf_op = 0;
    }
}

static INLINE void lazy(x86_t *c, int op, uint32_t res, uint32_t a, uint32_t b)
{
    c->lf_op = (uint8_t)op;
    c->lf_res = res;
    c->lf_a = a;
    c->lf_b = b;
}

/* SF, ZF and PF from a result (of width w), the flags in `which` from
 * `others`, the rest as they were
 */
static void set_szp(x86_t *c, uint32_t v, int w, uint32_t others, uint32_t which)
{
    materialize(c);
    uint32_t f = c->eflags & ~(SF | ZF | PF | which);
    v &= wmask[w];
    f |= v == 0 ? ZF : 0;
    f |= (v & wsign[w]) ? SF : 0;
    f |= parity_even(v) ? PF : 0;
    c->eflags = f | (others & which);
}

static INLINE void set_flag(x86_t *c, uint32_t flag, bool on)
{
    materialize(c);
    c->eflags = on ? (c->eflags | flag) : (c->eflags & ~flag);
}

/* EFLAGS as PUSHFD pushes it: bit 1 set, 3, 5 and 15 clear, VM and RF not
 * pushed (the pushed copy's are 0)
 */
static uint32_t get_eflags(const x86_t *c)
{
    return ((c->eflags & ~ARITH) | arith_flags(c) | 0x0002) & 0x00037FD7 & ~(uint32_t)(X86_RF | X86_VM);
}

uint32_t x386_get_eflags(const x86_t *c)
{
    return ((c->eflags & ~ARITH) | arith_flags(c) | 0x0002) & 0x00037FD7;
}

/* POPF/IRET: the bits `mask` allows (IOPL only at CPL 0, IF only at CPL <=
 * IOPL in protected mode; all of them in real mode)
 */
static void set_eflags(x86_t *c, uint32_t f, uint32_t mask)
{
    mask &= 0x00037FD5;
    c->eflags = (c->eflags & ~mask) | (f & mask) | 0x0002;
    c->lf_op = 0;
}

void x386_set_eflags(x86_t *c, uint32_t f)
{
    set_eflags(c, f, 0x7FD5);
}

static INLINE bool cond(const x86_t *c, int cc)
{
    bool r;
    switch (cc >> 1) {
    case 0: r = get_of(c); break;
    case 1: r = get_cf(c); break;
    case 2: r = get_zf(c); break;
    case 3: r = get_cf(c) || get_zf(c); break;
    case 4: r = get_sf(c); break;
    case 5: r = get_pf(c); break;
    case 6: r = get_sf(c) != get_of(c); break;
    default: r = get_zf(c) || get_sf(c) != get_of(c); break;
    }
    return r ^ (cc & 1);
}

/* ---- Faults ---- */

static NORETURN NOINLINE void fault_err(x86_t *c, int vector, uint16_t error)
{
    c->fault_vector = vector;
    c->fault_error = (uint16_t)(error | (c->ext ? 1 : 0));
    c->fault_has_error = PE(c) && (vector == 8 || (vector >= 10 && vector <= 14) || vector == 17);
    longjmp(c->fault_jmp, 1);
}

static NORETURN NOINLINE void fault(x86_t *c, int vector)
{
    fault_err(c, vector, 0);
}

static NORETURN NOINLINE void undefined(x86_t *c)
{
    fault(c, 6);
}

/* The descriptors' access byte */
enum {
    A_PRESENT = 0x80, A_SEG = 0x10, A_CODE = 0x08,
    A_CONFORM = 0x04, A_DOWN = 0x04, A_RW = 0x02, A_ACCESSED = 0x01,
};

static inline bool exec_only(const x86_seg_t *g)
{
    return (g->access & (A_SEG | A_CODE | A_RW)) == (A_SEG | A_CODE);
}

/* Beyond a segment's limits: interrupt 13 (12 in SS) */
static NORETURN NOINLINE void limit_fault(x86_t *c, int s)
{
    fault(c, s == SS ? 12 : 13);
}

/* ---- Memory: linear addresses ---- */

static NOINLINE uint8_t bus_rd8(x86_t *c, uint32_t lin)
{
    return c->bus.read(c->bus.ctx, lin);
}

static NOINLINE void bus_wr8(x86_t *c, uint32_t lin, uint8_t v)
{
    c->bus.write(c->bus.ctx, lin, v);
}

static INLINE uint8_t mem_rd8(x86_t *c, uint32_t lin)
{
    lin &= c->addr_mask;
    uintptr_t e = c->page[(lin >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
    if (LIKELY(!(e & X86_NO_READ))) {
        return ((const uint8_t *)(e & ~(uintptr_t)0xFFF))[lin & 0xFFF];
    }
    return bus_rd8(c, lin);
}

static INLINE void mem_wr8(x86_t *c, uint32_t lin, uint8_t v)
{
    lin &= c->addr_mask;
    uintptr_t e = c->page[(lin >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
    if (LIKELY(!(e & X86_NO_WRITE))) {
        ((uint8_t *)(e & ~(uintptr_t)0xFFF))[lin & 0xFFF] = v;
        return;
    }
    bus_wr8(c, lin, v);
}

static NOINLINE uint32_t mem_rd_bytes(x86_t *c, uint32_t lin, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        v |= (uint32_t)mem_rd8(c, lin + i) << (8 * i);
    }
    return v;
}

static NOINLINE void mem_wr_bytes(x86_t *c, uint32_t lin, uint32_t v, int n)
{
    for (int i = 0; i < n; i++) {
        mem_wr8(c, lin + i, (uint8_t)(v >> (8 * i)));
    }
}

static INLINE uint16_t mem_rd16(x86_t *c, uint32_t lin)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFE)) {
        uintptr_t e = c->page[(a >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
        if (LIKELY(!(e & X86_NO_READ))) {
            const uint8_t *p = (const uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            return (uint16_t)(p[0] | p[1] << 8);
        }
    }
    return (uint16_t)mem_rd_bytes(c, lin, 2);
}

static INLINE uint32_t mem_rd32(x86_t *c, uint32_t lin)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFC)) {
        uintptr_t e = c->page[(a >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
        if (LIKELY(!(e & X86_NO_READ))) {
            const uint8_t *p = (const uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        }
    }
    return mem_rd_bytes(c, lin, 4);
}

static INLINE void mem_wr16(x86_t *c, uint32_t lin, uint16_t v)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFE)) {
        uintptr_t e = c->page[(a >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
        if (LIKELY(!(e & X86_NO_WRITE))) {
            uint8_t *p = (uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            p[0] = (uint8_t)v;
            p[1] = (uint8_t)(v >> 8);
            return;
        }
    }
    mem_wr_bytes(c, lin, v, 2);
}

static INLINE void mem_wr32(x86_t *c, uint32_t lin, uint32_t v)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFC)) {
        uintptr_t e = c->page[(a >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
        if (LIKELY(!(e & X86_NO_WRITE))) {
            uint8_t *p = (uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            p[0] = (uint8_t)v;
            p[1] = (uint8_t)(v >> 8);
            p[2] = (uint8_t)(v >> 16);
            p[3] = (uint8_t)(v >> 24);
            return;
        }
    }
    mem_wr_bytes(c, lin, v, 4);
}

/* ---- Memory: segments ---- */

/* A segment's direct window: from offset 0 as far as its pages are one
 * piece of host memory that allows the access, cut to its limits (none
 * for an expand-down segment or an execute-only CS's reads)
 */
static NOINLINE void seg_window(x86_t *c, x86_seg_t *g)
{
    g->stale = false;
    uint32_t lin = g->base & c->addr_mask;
    uintptr_t e = c->page[(lin >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
    const uintptr_t host = (e & ~(uintptr_t)0xFFF) + (lin & 0xFFF);
    const uint32_t cap = g->rhi < 0x100000 ? g->rhi + 1 : 0x100000;    /* (1 MB at most) */
    uint32_t off = 0, rd = 0, wr = 0;
    bool can_rd = g->rlo == 0 && !exec_only(g), can_wr = g->wlo == 0 && g->wlo <= g->whi;
    while (off < 0x100000 && (can_rd || can_wr)) {
        lin = (g->base + off) & c->addr_mask;
        e = c->page[(lin >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
        if ((e & ~(uintptr_t)0xFFF) + (lin & 0xFFF) != host + off) {
            break;
        }
        off += 0x1000 - (lin & 0xFFF);
        can_rd &= !(e & X86_NO_READ);
        can_wr &= !(e & X86_NO_WRITE);
        if (can_rd) {
            rd = off;
        }
        if (can_wr) {
            wr = off;
        }
    }
    g->host = host;
    const uint32_t wcap = g->whi < 0x100000 ? g->whi + 1 : 0x100000;
    g->rd_lim = rd < cap ? rd : cap;
    g->wr_lim = wr < wcap ? wr : wcap;
    if (g->rlo != 0 || exec_only(g)) {
        g->rd_lim = 0;
    }
    if (g->wlo != 0 || g->wlo > g->whi) {
        g->wr_lim = 0;
    }
}

static INLINE void seg_stale(x86_seg_t *g)
{
    g->rd_lim = g->wr_lim = 0;
    g->stale = true;
}

/* An access of n bytes at off inside [lo, hi] (32 bits: no wrap) */
static INLINE bool inside(uint32_t off, int n, uint32_t lo, uint32_t hi)
{
    return off >= lo && off <= hi && hi - off >= (uint32_t)(n - 1);
}

static NOINLINE uint32_t rd_slow(x86_t *c, int s, uint32_t off, int n)
{
    x86_seg_t *g = &c->seg[s];
    if (g->stale) {
        seg_window(c, g);
        if (off < g->rd_lim && g->rd_lim - off >= (uint32_t)n) {
            const uint8_t *p = (const uint8_t *)g->host + off;
            uint32_t v = 0;
            for (int i = 0; i < n; i++) {
                v |= (uint32_t)p[i] << (8 * i);
            }
            return v;
        }
    }
    if (UNLIKELY(!inside(off, n, g->rlo, g->rhi) || exec_only(g))) {
        limit_fault(c, s);
    }
    uint32_t lin = g->base + off;
    switch (n) {
    case 1: return mem_rd8(c, lin);
    case 2: return mem_rd16(c, lin);
    default: return mem_rd32(c, lin);
    }
}

static NOINLINE void wr_slow(x86_t *c, int s, uint32_t off, uint32_t v, int n)
{
    x86_seg_t *g = &c->seg[s];
    if (g->stale) {
        seg_window(c, g);
        if (off < g->wr_lim && g->wr_lim - off >= (uint32_t)n) {
            uint8_t *p = (uint8_t *)g->host + off;
            for (int i = 0; i < n; i++) {
                p[i] = (uint8_t)(v >> (8 * i));
            }
            return;
        }
    }
    if (UNLIKELY(!inside(off, n, g->wlo, g->whi))) {
        limit_fault(c, s);
    }
    uint32_t lin = g->base + off;
    switch (n) {
    case 1: mem_wr8(c, lin, (uint8_t)v); break;
    case 2: mem_wr16(c, lin, (uint16_t)v); break;
    default: mem_wr32(c, lin, v); break;
    }
}

static INLINE uint8_t rd8(x86_t *c, int s, uint32_t off)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->rd_lim)) {
        return ((const uint8_t *)g->host)[off];
    }
    return (uint8_t)rd_slow(c, s, off, 1);
}

static INLINE uint16_t rd16(x86_t *c, int s, uint32_t off)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->rd_lim - 1 && g->rd_lim > 1)) {
        const uint8_t *p = (const uint8_t *)g->host + off;
        return (uint16_t)(p[0] | p[1] << 8);
    }
    return (uint16_t)rd_slow(c, s, off, 2);
}

static INLINE uint32_t rd32(x86_t *c, int s, uint32_t off)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->rd_lim - 3 && g->rd_lim > 3)) {
        const uint8_t *p = (const uint8_t *)g->host + off;
        return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
    }
    return rd_slow(c, s, off, 4);
}

static INLINE void wr8(x86_t *c, int s, uint32_t off, uint8_t v)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->wr_lim)) {
        ((uint8_t *)g->host)[off] = v;
        return;
    }
    wr_slow(c, s, off, v, 1);
}

static INLINE void wr16(x86_t *c, int s, uint32_t off, uint16_t v)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->wr_lim - 1 && g->wr_lim > 1)) {
        uint8_t *p = (uint8_t *)g->host + off;
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        return;
    }
    wr_slow(c, s, off, v, 2);
}

static INLINE void wr32(x86_t *c, int s, uint32_t off, uint32_t v)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->wr_lim - 3 && g->wr_lim > 3)) {
        uint8_t *p = (uint8_t *)g->host + off;
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        p[3] = (uint8_t)(v >> 24);
        return;
    }
    wr_slow(c, s, off, v, 4);
}

/* By width: 0 byte, 1 word, 2 doubleword */
static INLINE uint32_t rdw(x86_t *c, int s, uint32_t off, int w)
{
    return w == 0 ? rd8(c, s, off) : w == 1 ? rd16(c, s, off) : rd32(c, s, off);
}

static INLINE void wrw(x86_t *c, int s, uint32_t off, uint32_t v, int w)
{
    if (w == 0) {
        wr8(c, s, off, (uint8_t)v);
    } else if (w == 1) {
        wr16(c, s, off, (uint16_t)v);
    } else {
        wr32(c, s, off, v);
    }
}

/* ---- The stack: SP or ESP by SS's B bit ---- */

static INLINE bool stack32(const x86_t *c)
{
    return c->seg[SS].big;
}

static INLINE uint32_t sp_get(const x86_t *c)
{
    return stack32(c) ? c->r.d[4] : c->r.w[8];
}

static INLINE void sp_set(x86_t *c, uint32_t v)
{
    if (stack32(c)) {
        ESP = v;
    } else {
        SP = (uint16_t)v;
    }
}

static INLINE uint32_t sp_mask(const x86_t *c)
{
    return stack32(c) ? 0xFFFFFFFF : 0xFFFF;
}

static INLINE void push16(x86_t *c, uint16_t v)
{
    uint32_t sp = (sp_get(c) - 2) & sp_mask(c);
    wr16(c, SS, sp, v);
    sp_set(c, sp);
}

static INLINE void push32(x86_t *c, uint32_t v)
{
    uint32_t sp = (sp_get(c) - 4) & sp_mask(c);
    wr32(c, SS, sp, v);
    sp_set(c, sp);
}

static INLINE void push(x86_t *c, uint32_t v, bool o32)
{
    if (o32) {
        push32(c, v);
    } else {
        push16(c, (uint16_t)v);
    }
}

/* A segment register: with 32-bit operands ESP moves by 4 but only the
 * selector's 16 bits are written (the 386)
 */
static INLINE void push_sreg(x86_t *c, uint16_t sel, bool o32)
{
    uint32_t sp = (sp_get(c) - (o32 ? 4 : 2)) & sp_mask(c);
    wr16(c, SS, sp, sel);
    sp_set(c, sp);
}

static INLINE uint16_t pop16(x86_t *c)
{
    uint32_t sp = sp_get(c);
    uint16_t v = rd16(c, SS, sp);
    sp_set(c, (sp + 2) & sp_mask(c));
    return v;
}

static INLINE uint32_t pop32(x86_t *c)
{
    uint32_t sp = sp_get(c);
    uint32_t v = rd32(c, SS, sp);
    sp_set(c, (sp + 4) & sp_mask(c));
    return v;
}

static INLINE uint32_t pop(x86_t *c, bool o32)
{
    return o32 ? pop32(c) : pop16(c);
}

/* ---- Instruction fetch ----
 *
 * The bytes through a host pointer as on the 286 (code_t: p the next
 * byte, end where fast reads stop, base the host address of EIP 0), the
 * window a page long and cut to CS's limit; past it, fetch_slow().
 */
typedef struct {
    uintptr_t p, end, base;
} code_t;

#define EIP(q)  ((uint32_t)((q)->p - (q)->base))

static NOINLINE uint8_t fetch_slow(x86_t *c, uint32_t ip)
{
    if (UNLIKELY(ip - c->eip0 >= 15)) {
        fault(c, 13);               /* longer than 15 bytes */
    }
    const x86_seg_t *g = &c->seg[CS];
    if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
        fault(c, 13);
    }
    uint32_t lin = (g->base + ip) & c->addr_mask;
    uintptr_t e = c->page[(lin >> X86_PAGE_SHIFT) & (X86_PAGES - 1)];
    if (e & X86_NO_READ) {
        c->win_n = 0;
        c->fetch[0] = c->fetch[1] = (uintptr_t)ip + 1;
        c->fetch[2] = 0;
        return c->bus.read(c->bus.ctx, lin);
    }
    uint32_t n = 0x1000 - (lin & 0xFFF);
    if (n - 1 > g->rhi - ip) {
        n = g->rhi - ip + 1;
    }
    uintptr_t host = (e & ~(uintptr_t)0xFFF) + (lin & 0xFFF);
    c->win_lo = ip;
    c->win_n = n;
    c->win_base = host - ip;
    c->win_end = host + n;
    c->fetch[0] = host + 1;
    c->fetch[1] = host + n;
    c->fetch[2] = host - ip;
    if (c->resync) {
        /* (the 15-byte limit: no fast reads past the instruction's 15th) */
        uintptr_t cap = host + (15 - (ip - c->eip0));
        if (c->fetch[1] > cap) {
            c->fetch[1] = cap;
        }
    }
    return *(const uint8_t *)host;
}

static INLINE uint8_t fetch8(x86_t *c, code_t *q)
{
    if (LIKELY(q->p < q->end)) {
        return *(const uint8_t *)q->p++;
    }
    uint8_t b = fetch_slow(c, EIP(q));
    q->p = c->fetch[0];
    q->end = c->fetch[1];
    q->base = c->fetch[2];
    return b;
}

static INLINE uint16_t fetch16(x86_t *c, code_t *q)
{
    if (LIKELY(q->p + 1 < q->end)) {
        const uint8_t *b = (const uint8_t *)q->p;
        q->p += 2;
        return (uint16_t)(b[0] | b[1] << 8);
    }
    uint16_t lo = fetch8(c, q);
    return (uint16_t)(lo | fetch8(c, q) << 8);
}

static INLINE uint32_t fetch32(x86_t *c, code_t *q)
{
    if (LIKELY(q->p + 3 < q->end)) {
        const uint8_t *b = (const uint8_t *)q->p;
        q->p += 4;
        return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
    }
    uint32_t lo = fetch16(c, q);
    return lo | (uint32_t)fetch16(c, q) << 16;
}

static INLINE uint32_t fetchw(x86_t *c, code_t *q, bool o32)
{
    return o32 ? fetch32(c, q) : fetch16(c, q);
}

static INLINE void code_start(x86_t *c, code_t *q, uint32_t ip)
{
    c->resync = false;
    if (LIKELY(ip - c->win_lo < c->win_n)) {
        q->base = c->win_base;
        q->p = q->base + ip;
        q->end = c->win_end;
    } else {
        q->base = 0;
        q->p = q->end = ip;
    }
}

/* ---- Segments ---- */

static void real_seg(x86_t *c, int s, uint16_t sel)
{
    x86_seg_t *g = &c->seg[s];
    g->sel = sel;
    g->base = (uint32_t)sel << 4;
    seg_stale(g);
    if (s == CS) {
        c->win_n = 0;
        c->resync = true;
    }
}

static void pm_load_seg(x86_t *c, int s, uint16_t sel);

static INLINE void load_seg(x86_t *c, int s, uint16_t sel)
{
    if (UNLIKELY(PE(c))) {
        pm_load_seg(c, s, sel);
        return;
    }
    /* Real mode: only the base changes (the limits stay as they were:
     * "unreal" segments)
     */
    real_seg(c, s, sel);
}

/* Protected mode comes later: until then a segment load there faults */
static NOINLINE void pm_load_seg(x86_t *c, int s, uint16_t sel)
{
    (void)s;
    (void)sel;
    fault(c, 13);
}

/* ---- ModR/M ---- */

typedef struct {
    uint8_t mod, reg, rm;
    uint8_t seg;
    uint32_t off;
} modrm_t;

/* The effective address. 16-bit forms as the 8086's, the offset wrapping
 * at 64 KB; 32-bit ones with the SIB byte and 32-bit displacements. The
 * SIB rows with no index (100) but a scale: the 386EX scales the base
 * (the suite's hardware does so; Intel's tables leave them out).
 */
static INLINE void decode(x86_t *c, code_t *q, modrm_t *m, int so, bool a32)
{
    uint8_t b = fetch8(c, q);
    m->mod = b >> 6;
    m->reg = (b >> 3) & 7;
    m->rm = b & 7;
    if (m->mod == 3) {
        m->seg = DS;
        m->off = 0;
        return;
    }
    uint32_t off;
    uint8_t seg = DS;
    if (!a32) {
        switch (m->rm) {
        case 0: off = (uint32_t)R16(3) + R16(6); break;
        case 1: off = (uint32_t)R16(3) + R16(7); break;
        case 2: off = (uint32_t)R16(5) + R16(6); seg = SS; break;
        case 3: off = (uint32_t)R16(5) + R16(7); seg = SS; break;
        case 4: off = R16(6); break;
        case 5: off = R16(7); break;
        case 6:
            if (m->mod == 0) {
                off = fetch16(c, q);
            } else {
                off = R16(5);
                seg = SS;
            }
            break;
        default: off = R16(3); break;
        }
        if (m->mod == 1) {
            off += (uint32_t)(int32_t)(int8_t)fetch8(c, q);
        } else if (m->mod == 2) {
            off += fetch16(c, q);
        }
        off &= 0xFFFF;
    } else {
        if (m->rm == 4) {
            uint8_t sib = fetch8(c, q);
            int scale = sib >> 6, index = (sib >> 3) & 7, base = sib & 7;
            if (base == 5 && m->mod == 0) {
                off = fetch32(c, q);
            } else {
                off = R32(base);
                if (base == 4 || base == 5) {
                    seg = SS;
                }
            }
            if (index != 4) {
                off += R32(index) << scale;
            } else if (scale != 0 && !(base == 5 && m->mod == 0)) {
                off = off << scale;     /* (the undefined rows: the base scaled) */
            }
        } else if (m->rm == 5 && m->mod == 0) {
            off = fetch32(c, q);
        } else {
            off = R32(m->rm);
            if (m->rm == 5) {
                seg = SS;
            }
        }
        if (m->mod == 1) {
            off += (uint32_t)(int32_t)(int8_t)fetch8(c, q);
        } else if (m->mod == 2) {
            off += fetch32(c, q);
        }
    }
    m->seg = so >= 0 ? (uint8_t)so : seg;
    m->off = off;
}

static INLINE uint32_t reg_get(x86_t *c, int r, int w)
{
    return w == 0 ? R8(r) : w == 1 ? R16(r) : R32(r);
}

static INLINE void reg_set(x86_t *c, int r, uint32_t v, int w)
{
    if (w == 0) {
        R8(r) = (uint8_t)v;
    } else if (w == 1) {
        R16(r) = (uint16_t)v;
    } else {
        R32(r) = v;
    }
}

static INLINE uint32_t get_rm(x86_t *c, const modrm_t *m, int w)
{
    return m->mod == 3 ? reg_get(c, m->rm, w) : rdw(c, m->seg, m->off, w);
}

static INLINE void set_rm(x86_t *c, const modrm_t *m, uint32_t v, int w)
{
    if (m->mod == 3) {
        reg_set(c, m->rm, v, w);
    } else {
        wrw(c, m->seg, m->off, v, w);
    }
}

/* ---- Arithmetic ---- */

/* ADD OR ADC SBB AND SUB XOR CMP on width w */
static INLINE uint32_t alu(x86_t *c, int op, uint32_t a, uint32_t b, int w)
{
    const uint32_t mask = wmask[w];
    uint32_t r;
    switch (op) {
    case 0: r = (a + b) & mask; lazy(c, LF3(K_ADD, w), r, a, b); break;
    case 1: r = a | b; lazy(c, LF3(K_LOG, w), r, a, b); break;
    case 2: {
        uint32_t cin = get_cf(c);
        r = (a + b + cin) & mask;
        lazy(c, LF3(K_ADD, w), r, a, b);
        break;
    }
    case 3: {
        uint32_t cin = get_cf(c);
        r = (a - b - cin) & mask;
        lazy(c, LF3(K_SUB, w), r, a, b);
        break;
    }
    case 4: r = a & b; lazy(c, LF3(K_LOG, w), r, a, b); break;
    case 5: case 7: r = (a - b) & mask; lazy(c, LF3(K_SUB, w), r, a, b); break;
    default: r = a ^ b; lazy(c, LF3(K_LOG, w), r, a, b); break;
    }
    return r;
}

static INLINE uint32_t inc(x86_t *c, uint32_t a, int w)
{
    materialize(c);                 /* (CF kept in eflags) */
    uint32_t r = (a + 1) & wmask[w];
    lazy(c, LF3(K_INC, w), r, a, 1);
    return r;
}

static INLINE uint32_t dec(x86_t *c, uint32_t a, int w)
{
    materialize(c);
    uint32_t r = (a - 1) & wmask[w];
    lazy(c, LF3(K_DEC, w), r, a, 1);
    return r;
}

/* ROL ROR RCL RCR SHL SHR SAL SAR: the count masked to 5 bits */
static uint32_t shift(x86_t *c, int op, uint32_t v, unsigned count, int w)
{
    const int bits = 8 << w;
    const uint32_t mask = wmask[w], sign = wsign[w];
    count &= 31;
    if (count == 0) {
        return v;
    }
    materialize(c);
    uint32_t f = c->eflags;
    uint32_t r = v & mask;
    bool cf = (f & CF) != 0;
    switch (op) {
    case 0: {       /* ROL */
        unsigned n = count % bits;
        if (n) {
            r = ((r << n) | (r >> (bits - n))) & mask;
        }
        cf = r & 1;
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | ((((r & sign) != 0) ^ cf) ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 1: {       /* ROR */
        unsigned n = count % bits;
        if (n) {
            r = ((r >> n) | (r << (bits - n))) & mask;
        }
        cf = (r & sign) != 0;
        bool b2 = (r & (sign >> 1)) != 0;
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | ((cf ^ b2) ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 2: {       /* RCL: through CF, bits + 1 wide */
        unsigned n = count % (bits + 1);
        for (unsigned i = 0; i < n; i++) {
            bool out = (r & sign) != 0;
            r = ((r << 1) | cf) & mask;
            cf = out;
        }
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | ((((r & sign) != 0) ^ cf) ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 3: {       /* RCR: OF the result's top two bits apart, for any count
                       (one that rotates nothing too) */
        unsigned n = count % (bits + 1);
        for (unsigned i = 0; i < n; i++) {
            bool out = r & 1;
            r = (r >> 1) | (cf ? sign : 0);
            cf = out;
        }
        bool of = ((r & sign) != 0) ^ ((r & (sign >> 1)) != 0);
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | (of ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 4: case 6: {   /* SHL, SAL; past the width (bytes and words) a
                           multiple of it shifts by the width, others leave
                           CF clear (the 386EX) */
        if (count <= (unsigned)bits) {
            cf = (r >> (bits - count)) & 1;
            r = count < 32 ? (r << count) & mask : 0;
        } else {
            cf = (count % bits) == 0 && (r & 1);
            r = 0;
        }
        bool of = ((r & sign) != 0) ^ cf;
        f = (f & ~(CF | OF | AF)) | (cf ? CF : 0) | (of ? OF : 0);
        c->eflags = f;
        set_szp(c, r, w, 0, 0);
        return r;
    }
    case 5: {       /* SHR: OF the result's top two bits apart (the original's
                       top bit for a count of 1) */
        if (count <= (unsigned)bits) {
            cf = (r >> (count - 1)) & 1;
            r = count < 32 ? r >> count : 0;
        } else {
            cf = (count % bits) == 0 && (r & sign);
            r = 0;
        }
        bool of = ((r & sign) != 0) ^ ((r & (sign >> 1)) != 0);
        f = (f & ~(CF | OF | AF)) | (cf ? CF : 0) | (of ? OF : 0);
        c->eflags = f;
        set_szp(c, r, w, 0, 0);
        return r;
    }
    default: {      /* SAR */
        int32_t s = (int32_t)(r << (32 - bits)) >> (32 - bits);
        unsigned n = count < (unsigned)bits ? count : (unsigned)bits;
        cf = (s >> (n - 1)) & 1;
        s >>= (n < 32 ? n : 31);
        r = (uint32_t)s & mask;
        f = (f & ~(CF | OF | AF)) | (cf ? CF : 0);
        c->eflags = f;
        set_szp(c, r, w, 0, 0);
        return r;
    }
    }
}

/* SHLD/SHRD: dst shifted, bits from src coming in (count mod 32) */
static uint32_t shiftd(x86_t *c, bool left, uint32_t dst, uint32_t src, unsigned count, int w)
{
    const int bits = 8 << w;
    count &= 31;
    if (count == 0) {
        return dst;
    }
    materialize(c);
    uint32_t r;
    bool cf;
    const uint32_t sign = wsign[w];
    if (w == 1) {
        /* 16 bits, counts up to 31: a 48-bit pattern, dst:src:src shifted
         * left (src:src:dst right), as the 386EX does for counts over 16
         */
        const uint64_t d = dst & 0xFFFF, sr = src & 0xFFFF;
        if (left) {
            uint64_t y = ((d << 32) | (sr << 16) | sr) << count;
            r = (uint32_t)(y >> 32) & 0xFFFF;
            cf = (y >> 48) & 1;
        } else {
            uint64_t x = (sr << 32) | (sr << 16) | d;
            r = (uint32_t)(x >> count) & 0xFFFF;
            cf = (x >> (count - 1)) & 1;
        }
    } else {
        if (left) {
            uint64_t y = (((uint64_t)dst << 32) | src) << count;
            r = (uint32_t)(y >> 32);
            cf = (dst >> (32 - count)) & 1;
        } else {
            uint64_t y = (((uint64_t)src << 32) | dst) >> count;
            r = (uint32_t)y;
            cf = (dst >> (count - 1)) & 1;
        }
    }
    (void)bits;
    bool of = ((r ^ dst) & sign) != 0;
    c->eflags = (c->eflags & ~(CF | OF | AF)) | (cf ? CF : 0) | (of ? OF : 0);
    set_szp(c, r, w, 0, 0);
    return r;
}

static NOINLINE void div_error(x86_t *c)
{
    fault(c, 0);
}

/* MUL IMUL DIV IDIV (group 3's /4-/7) on width w */
static void muldiv(x86_t *c, int op, uint32_t v, int w)
{
    materialize(c);
    switch (op) {
    case 4: {       /* MUL */
        bool hi;
        if (w == 0) {
            uint16_t r = (uint16_t)(AL * (uint8_t)v);
            AX = r;
            hi = (r >> 8) != 0;
            set_szp(c, (uint32_t)AH, 0, 0, 0);
        } else if (w == 1) {
            uint32_t r = (uint32_t)AX * (uint16_t)v;
            AX = (uint16_t)r;
            DX = (uint16_t)(r >> 16);
            hi = (r >> 16) != 0;
            set_szp(c, (uint32_t)AX, 1, 0, 0);
        } else {
            uint64_t r = (uint64_t)EAX * v;
            EAX = (uint32_t)r;
            EDX = (uint32_t)(r >> 32);
            hi = (r >> 32) != 0;
            set_szp(c, EAX, 2, 0, 0);
        }
        c->eflags = (c->eflags & ~(CF | OF)) | (hi ? CF | OF : 0);
        break;
    }
    case 5: {       /* IMUL */
        bool over;
        if (w == 0) {
            int16_t r = (int16_t)((int8_t)AL * (int8_t)v);
            AX = (uint16_t)r;
            over = r != (int8_t)r;
            set_szp(c, (uint32_t)AH, 0, 0, 0);
        } else if (w == 1) {
            int32_t r = (int32_t)(int16_t)AX * (int16_t)v;
            AX = (uint16_t)r;
            DX = (uint16_t)((uint32_t)r >> 16);
            over = r != (int16_t)r;
            set_szp(c, (uint32_t)AX, 1, 0, 0);
        } else {
            int64_t r = (int64_t)(int32_t)EAX * (int32_t)v;
            EAX = (uint32_t)r;
            EDX = (uint32_t)((uint64_t)r >> 32);
            over = r != (int32_t)r;
            set_szp(c, EAX, 2, 0, 0);
        }
        c->eflags = (c->eflags & ~(CF | OF)) | (over ? CF | OF : 0);
        break;
    }
    case 6: {       /* DIV */
        if (w == 0) {
            uint8_t d = (uint8_t)v;
            if (d == 0 || AX / d > 0xFF) {
                div_error(c);
            }
            uint16_t n = AX;
            AL = (uint8_t)(n / d);
            AH = (uint8_t)(n % d);
        } else if (w == 1) {
            uint16_t d = (uint16_t)v;
            uint32_t n = (uint32_t)DX << 16 | AX;
            if (d == 0 || n / d > 0xFFFF) {
                div_error(c);
            }
            AX = (uint16_t)(n / d);
            DX = (uint16_t)(n % d);
        } else {
            uint64_t n = (uint64_t)EDX << 32 | EAX;
            if (v == 0 || n / v > 0xFFFFFFFFu) {
                div_error(c);
            }
            EAX = (uint32_t)(n / v);
            EDX = (uint32_t)(n % v);
        }
        break;
    }
    default: {      /* IDIV */
        if (w == 0) {
            int8_t d = (int8_t)v;
            int16_t n = (int16_t)AX;
            if (d == 0) {
                div_error(c);
            }
            int32_t qt = n / d;
            if (qt > 127 || qt < -128) {
                div_error(c);
            }
            AL = (uint8_t)qt;
            AH = (uint8_t)(n % d);
        } else if (w == 1) {
            int16_t d = (int16_t)v;
            int32_t n = (int32_t)((uint32_t)DX << 16 | AX);
            if (d == 0) {
                div_error(c);
            }
            int64_t qt = (int64_t)n / d;
            if (qt > 32767 || qt < -32768) {
                div_error(c);
            }
            AX = (uint16_t)qt;
            DX = (uint16_t)((int64_t)n % d);
        } else {
            int32_t d = (int32_t)v;
            int64_t n = (int64_t)((uint64_t)EDX << 32 | EAX);
            if (d == 0 || (n == INT64_MIN && d == -1)) {
                div_error(c);
            }
            int64_t qt = n / d;
            if (qt > 2147483647LL || qt < -2147483648LL) {
                div_error(c);
            }
            EAX = (uint32_t)qt;
            EDX = (uint32_t)(n % d);
        }
        break;
    }
    }
}

/* IMUL r, r/m (, imm): the low half, CF and OF if it didn't fit */
static uint32_t imul2(x86_t *c, uint32_t a, uint32_t b, int w)
{
    materialize(c);
    bool over;
    uint32_t r;
    if (w == 1) {
        int32_t x = (int32_t)(int16_t)a * (int16_t)b;
        r = (uint16_t)x;
        over = x != (int16_t)x;
    } else {
        int64_t x = (int64_t)(int32_t)a * (int32_t)b;
        r = (uint32_t)x;
        over = x != (int32_t)x;
    }
    set_szp(c, r, w, 0, 0);
    c->eflags = (c->eflags & ~(CF | OF)) | (over ? CF | OF : 0);
    return r;
}

/* ---- BCD ---- */

static void daa(x86_t *c)
{
    materialize(c);
    uint8_t al = AL;
    bool cf = c->eflags & CF, af = c->eflags & AF;
    bool ncf = false, naf = false;
    if ((al & 0x0F) > 9 || af) {
        AL = (uint8_t)(AL + 6);
        ncf = cf || al > 0xF9;
        naf = true;
    }
    if (al > 0x99 || cf) {
        AL = (uint8_t)(AL + 0x60);
        ncf = true;
    }
    uint8_t r = AL;
    bool of = (~al & r & 0x80) != 0;
    set_szp(c, r, 0, (ncf ? CF : 0) | (naf ? AF : 0) | (of ? OF : 0), CF | AF | OF);
}

static void das(x86_t *c)
{
    materialize(c);
    uint8_t al = AL;
    bool cf = c->eflags & CF, af = c->eflags & AF;
    bool ncf = false, naf = false;
    if ((al & 0x0F) > 9 || af) {
        AL = (uint8_t)(AL - 6);
        ncf = cf || al < 6;
        naf = true;
    }
    if (al > 0x99 || cf) {
        AL = (uint8_t)(AL - 0x60);
        ncf = true;
    }
    uint8_t r = AL;
    bool of = (al & ~r & 0x80) != 0;
    set_szp(c, r, 0, (ncf ? CF : 0) | (naf ? AF : 0) | (of ? OF : 0), CF | AF | OF);
}

static void aaa(x86_t *c)
{
    materialize(c);
    bool adj = (AL & 0x0F) > 9 || (c->eflags & AF);
    if (adj) {
        AX = (uint16_t)(AX + 0x106);
    }
    AL &= 0x0F;
    set_szp(c, AL, 0, adj ? CF | AF : 0, CF | AF);
}

static void aas(x86_t *c)
{
    materialize(c);
    bool adj = (AL & 0x0F) > 9 || (c->eflags & AF);
    if (adj) {
        AX = (uint16_t)(AX - 6);
        AH--;
    }
    AL &= 0x0F;
    set_szp(c, AL, 0, adj ? CF | AF : 0, CF | AF);
}

/* ---- I/O (IOPL and the TSS's bitmap come with protected mode) ---- */

static uint8_t in8(x86_t *c, uint16_t port)
{
    return c->bus.in(c->bus.ctx, port);
}

static void out8(x86_t *c, uint16_t port, uint8_t v)
{
    c->bus.out(c->bus.ctx, port, v);
}

static uint16_t in16(x86_t *c, uint16_t port)
{
    if (c->bus.inw) {
        return c->bus.inw(c->bus.ctx, port);
    }
    uint16_t lo = in8(c, port);
    return (uint16_t)(lo | in8(c, (uint16_t)(port + 1)) << 8);
}

static void out16(x86_t *c, uint16_t port, uint16_t v)
{
    if (c->bus.outw) {
        c->bus.outw(c->bus.ctx, port, v);
        return;
    }
    out8(c, port, (uint8_t)v);
    out8(c, (uint16_t)(port + 1), (uint8_t)(v >> 8));
}

static uint32_t in_w(x86_t *c, uint16_t port, int w)
{
    if (w == 0) {
        return in8(c, port);
    }
    if (w == 1) {
        return in16(c, port);
    }
    uint32_t lo = in16(c, port);
    return lo | (uint32_t)in16(c, (uint16_t)(port + 2)) << 16;
}

static void out_w(x86_t *c, uint16_t port, uint32_t v, int w)
{
    if (w == 0) {
        out8(c, port, (uint8_t)v);
    } else if (w == 1) {
        out16(c, port, (uint16_t)v);
    } else {
        out16(c, port, (uint16_t)v);
        out16(c, (uint16_t)(port + 2), (uint16_t)(v >> 16));
    }
}

/* ---- Control transfer ---- */

static INLINE void set_ip(x86_t *c, uint32_t ip)
{
    c->eip = ip;
    c->ip_set = true;
    c->resync = true;
}

/* A near jump: inside CS's limit, or #GP (EIP not changed) */
static INLINE void jump(x86_t *c, code_t *q, uint32_t ip)
{
    const x86_seg_t *g = &c->seg[CS];
    if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
        fault(c, 13);
    }
    if (LIKELY(ip - c->win_lo < c->win_n)) {
        q->base = c->win_base;
        q->p = q->base + ip;
        q->end = c->win_end;
        return;
    }
    set_ip(c, ip);
}

static void far_jump(x86_t *c, code_t *q, uint16_t cs, uint32_t ip)
{
    if (!PE(c)) {
        const x86_seg_t *g = &c->seg[CS];
        if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
            fault(c, 13);           /* (CS as it was in the frame) */
        }
    }
    load_seg(c, CS, cs);
    jump(c, q, ip);
}

/* Interrupt n, real mode: FLAGS, CS and IP (16 bits each) on the stack,
 * IF, TF and RF off, the vector from IDTR's table (beyond its limit:
 * interrupt 8, and then a shutdown)
 */
static NOINLINE void interrupt(x86_t *c, uint8_t n)
{
    if (UNLIKELY(PE(c))) {
        fault(c, 13);               /* (protected mode comes later) */
    }
    if (c->in_run && n * 4u + 3 > c->idtr.limit) {
        fault(c, 8);
    }
    /* The vector first (the frame may overwrite it), then the pushes */
    uint32_t v = c->idtr.base + n * 4u;
    uint16_t ip = mem_rd16(c, v), cs = mem_rd16(c, v + 2);
    push16(c, (uint16_t)get_eflags(c));
    push16(c, c->seg[CS].sel);
    push16(c, (uint16_t)c->eip);
    c->eflags &= ~(uint32_t)(IF | TF | X86_RF);
    real_seg(c, CS, cs);
    set_ip(c, ip);
}

void x386_interrupt(x86_t *c, uint8_t n)
{
    interrupt(c, n);
}

/* IP past the instruction's bytes so far (before what reads EIP) */
static INLINE void sync(x86_t *c, const code_t *q)
{
    c->eip = EIP(q);
}

/* ---- String instructions ---- */

static inline bool interrupt_due(const x86_t *c)
{
    return c->nmi || (c->intr && (c->eflags & IF));
}

/* MOVS CMPS STOS LODS SCAS INS OUTS, one element (width w) at a time;
 * with a repeat until the count runs out (or the condition fails), or the
 * run's time is up or an interrupt is due: then EIP back to the
 * instruction (its prefixes), which goes on from where it stopped.
 */
static NOINLINE void string_op(x86_t *c, uint8_t op, int rep, int so, int w, bool a32)
{
    const int src = so >= 0 ? so : DS;
    const uint32_t amask = a32 ? 0xFFFFFFFF : 0xFFFF;
    const int step = (c->eflags & DF) ? -(1 << w) : (1 << w);
#define SIDX    (a32 ? ESI : (uint32_t)R16(6))
#define DIDX    (a32 ? EDI : (uint32_t)R16(7))
#define SI_ADV  do { if (a32) ESI += step; else R16(6) = (uint16_t)(R16(6) + step); } while (0)
#define DI_ADV  do { if (a32) EDI += step; else R16(7) = (uint16_t)(R16(7) + step); } while (0)
#define COUNT   (a32 ? ECX : (uint32_t)CX)
#define COUNT_DEC do { if (a32) ECX--; else CX--; } while (0)
    (void)amask;
    for (;;) {
        if (rep && COUNT == 0) {
            break;
        }
        switch (op) {
        case 0xA4: case 0xA5:       /* MOVS */
            wrw(c, ES, DIDX, rdw(c, src, SIDX, w), w);
            SI_ADV;
            DI_ADV;
            break;
        case 0xA6: case 0xA7: {     /* CMPS */
            uint32_t a = rdw(c, src, SIDX, w), b = rdw(c, ES, DIDX, w);
            alu(c, 7, a, b, w);
            SI_ADV;
            DI_ADV;
            break;
        }
        case 0xAA: case 0xAB:       /* STOS */
            wrw(c, ES, DIDX, reg_get(c, 0, w), w);
            DI_ADV;
            break;
        case 0xAC: case 0xAD:       /* LODS */
            reg_set(c, 0, rdw(c, src, SIDX, w), w);
            SI_ADV;
            break;
        case 0xAE: case 0xAF:       /* SCAS */
            alu(c, 7, reg_get(c, 0, w), rdw(c, ES, DIDX, w), w);
            DI_ADV;
            break;
        case 0x6C: case 0x6D: {     /* INS: the write's faults before the read */
            uint32_t d = DIDX;
            wrw(c, ES, d, rdw(c, ES, d, w), w);
            wrw(c, ES, d, in_w(c, DX, w), w);
            DI_ADV;
            break;
        }
        default:                    /* OUTS */
            out_w(c, DX, rdw(c, src, SIDX, w), w);
            SI_ADV;
            break;
        }
        c->clk += 4;
        if (!rep) {
            return;
        }
        COUNT_DEC;
        if ((op & 0xF6) == 0xA6 && get_zf(c) != (rep == 0xF3)) {
            return;                 /* REPE/REPNE: the condition failed */
        }
        if (COUNT == 0) {
            return;
        }
        if (!c->single && (c->clk >= c->budget || interrupt_due(c))) {
            set_ip(c, c->eip0);     /* (goes on later) */
            return;
        }
    }
#undef SIDX
#undef DIDX
#undef SI_ADV
#undef DI_ADV
#undef COUNT
#undef COUNT_DEC
}

/* ---- Bit tests ---- */

/* BT BTS BTR BTC (op 4-7 as group 8's reg): a register's bit, or memory's
 * at a signed bit offset from the operand (register forms only; the
 * immediate's is taken modulo the width)
 */
static void bit_op(x86_t *c, const modrm_t *m, int op, uint32_t bit, bool imm, int w, bool a32)
{
    const int bits = 8 << w;
    uint32_t v;
    bool on;
    materialize(c);
    if (m->mod == 3) {
        bit &= bits - 1;
        v = reg_get(c, m->rm, w);
        on = (v >> bit) & 1;
        switch (op) {
        case 5: v |= 1u << bit; break;
        case 6: v &= ~(1u << bit); break;
        case 7: v ^= 1u << bit; break;
        }
        if (op != 4) {
            reg_set(c, m->rm, v, w);
        }
    } else {
        uint32_t off = m->off;
        if (imm) {
            bit &= bits - 1;
        } else {
            int32_t sbit = w == 1 ? (int32_t)(int16_t)bit : (int32_t)bit;
            off += (uint32_t)((sbit >> (w == 1 ? 4 : 5)) * (bits / 8));
            if (!a32) {
                off &= 0xFFFF;
            }
            bit = (uint32_t)sbit & (bits - 1);
        }
        v = rdw(c, m->seg, off, w);
        on = (v >> bit) & 1;
        switch (op) {
        case 5: v |= 1u << bit; break;
        case 6: v &= ~(1u << bit); break;
        case 7: v ^= 1u << bit; break;
        }
        if (op != 4) {
            wrw(c, m->seg, off, v, w);
        }
    }
    c->eflags = (c->eflags & ~CF) | (on ? CF : 0);
}

/* ---- Control registers ---- */

static void set_cr0(x86_t *c, uint32_t v)
{
    /* PE MP EM TS ET and PG; the reserved bits as they read */
    c->cr0 = (c->cr0 & 0x7FFFFFE0) | (v & 0x8000001F);
    c->win_n = 0;
    c->resync = true;
}

/* ---- The instruction ---- */

static NOINLINE void esc_fpu(x86_t *c, uint8_t op, const modrm_t *m)
{
    if (c->cr0 & (X86_CR0_EM | X86_CR0_TS)) {
        fault(c, 7);                /* the coprocessor isn't there, or its state is another task's */
    }
    if (!c->has_fpu) {
        return;
    }
    uint8_t buf[94];
    int rd = 0, wr = 0;
    if (m->mod != 3) {
        x87_operand(op, m->reg, &rd, &wr);
        for (int i = 0; i < rd || i < wr; i++) {
            buf[i] = rd8(c, m->seg, m->off + i);
        }
    }
    bool error = c->fpu.error;
    c->clk += x87_exec(c, op, m->mod, m->reg, m->rm, buf, (uint16_t)m->off, c->seg[m->seg].sel);
    for (int i = 0; i < wr; i++) {
        wr8(c, m->seg, m->off + i, buf[i]);
    }
    if (c->fpu.error != error && c->bus.fpu_error) {
        c->bus.fpu_error(c->bus.ctx, c->fpu.error);
    }
}

static NOINLINE void op_0f(x86_t *c, code_t *q, int so, bool o32, bool a32, bool lock);

/* LOCK is allowed on these with a memory destination only (else #UD) */
static INLINE void lock_check(x86_t *c, bool lock, const modrm_t *m)
{
    if (UNLIKELY(lock && m->mod == 3)) {
        undefined(c);
    }
}

static INLINE void execute_op(x86_t *c, code_t *q)
{
    modrm_t m;
    uint32_t v;
    int so = -1, rep = 0;
    bool o32 = c->seg[CS].big, a32 = o32, lock = false, capped = false;
#define ds  (so >= 0 ? so : DS)
#define OW  (o32 ? 2 : 1)

    uint8_t op = fetch8(c, q);
dispatch:
    switch (op) {
    case 0x26: case 0x2E: case 0x36: case 0x3E:
        so = (op >> 3) & 3;
        goto prefix;
    case 0x64: case 0x65:
        so = op - 0x60;             /* FS, GS */
        goto prefix;
    case 0x66:
        o32 = !c->seg[CS].big;
        goto prefix;
    case 0x67:
        a32 = !c->seg[CS].big;
        goto prefix;
    case 0xF0:
        lock = true;
        goto prefix;
    case 0xF2: case 0xF3:
        rep = op;
    prefix:
        if (!capped) {
            /* Prefixes make an instruction longer than 15 bytes: the fast
             * reads cut at its 15th (back after it: resync)
             */
            uintptr_t cap = q->base + c->eip0 + 15;
            if (q->end > cap) {
                q->end = cap;
            }
            c->resync = true;
            capped = true;
        }
        op = fetch8(c, q);
        goto dispatch;

    /* ADD OR ADC SBB AND SUB XOR CMP */
#define ALU(f) \
    case 0x00 + f: case 0x08 + f: case 0x10 + f: case 0x18 + f: \
    case 0x20 + f: case 0x28 + f: case 0x30 + f: case 0x38 + f:
    ALU(0) ALU(1) ALU(2) ALU(3) {
        const int w = (op & 1) ? OW : 0, aop = op >> 3;
        decode(c, q, &m, so, a32);
        if (op & 2) {
            if (lock) {
                undefined(c);
            }
            v = alu(c, aop, reg_get(c, m.reg, w), get_rm(c, &m, w), w);
            if (aop != 7) {
                reg_set(c, m.reg, v, w);
            }
        } else {
            if (aop == 7 && lock) {
                undefined(c);
            }
            lock_check(c, lock, &m);
            v = alu(c, aop, get_rm(c, &m, w), reg_get(c, m.reg, w), w);
            if (aop != 7) {
                set_rm(c, &m, v, w);
            }
        }
        c->clk += m.mod == 3 ? 2 : 7;
        break;
    }
    ALU(4) ALU(5) {
        const int w = (op & 1) ? OW : 0, aop = op >> 3;
        if (lock) {
            undefined(c);
        }
        v = alu(c, aop, reg_get(c, 0, w), w == 0 ? fetch8(c, q) : fetchw(c, q, o32), w);
        if (aop != 7) {
            reg_set(c, 0, v, w);
        }
        c->clk += 2;
        break;
    }
#undef ALU

    case 0x06: case 0x0E: case 0x16: case 0x1E:     /* PUSH seg */
        if (lock) {
            undefined(c);
        }
        push_sreg(c, c->seg[(op >> 3) & 3].sel, o32);
        c->clk += 2;
        break;
    case 0x07: case 0x17: case 0x1F: {              /* POP seg */
        if (lock) {
            undefined(c);
        }
        const int s = (op >> 3) & 3;
        uint32_t sp = sp_get(c);
        uint16_t sel = rd16(c, SS, sp);
        load_seg(c, s, sel);
        sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
        if (s == SS) {
            c->inhibit = true;
        }
        c->clk += 7;
        break;
    }
    case 0x0F:
        op_0f(c, q, so, o32, a32, lock);
        break;
    case 0x27: if (lock) undefined(c); daa(c); c->clk += 4; break;
    case 0x2F: if (lock) undefined(c); das(c); c->clk += 4; break;
    case 0x37: if (lock) undefined(c); aaa(c); c->clk += 4; break;
    case 0x3F: if (lock) undefined(c); aas(c); c->clk += 4; break;

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        if (lock) {
            undefined(c);
        }
        reg_set(c, op & 7, inc(c, reg_get(c, op & 7, OW), OW), OW);
        c->clk += 2;
        break;
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        if (lock) {
            undefined(c);
        }
        reg_set(c, op & 7, dec(c, reg_get(c, op & 7, OW), OW), OW);
        c->clk += 2;
        break;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        if (lock) {
            undefined(c);
        }
        push(c, reg_get(c, op & 7, OW), o32);       /* (PUSH SP: the value before) */
        c->clk += 2;
        break;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        if (lock) {
            undefined(c);
        }
        v = pop(c, o32);
        reg_set(c, op & 7, v, OW);
        c->clk += 4;
        break;
    case 0x60: {                                    /* PUSHA, PUSHAD */
        if (lock) {
            undefined(c);
        }
        /* From the lowest address up (EDI first): a fault leaves what was
         * written so far (the 386)
         */
        uint32_t sp = sp_get(c), n = o32 ? 4 : 2;
        for (int r = 7; r >= 0; r--) {
            uint32_t val = r == 4 ? sp : reg_get(c, r, OW);
            uint32_t at = (sp - (r + 1) * n) & sp_mask(c);
            wrw(c, SS, at, val, OW);
        }
        sp_set(c, (sp - 8 * n) & sp_mask(c));
        c->clk += 18;
        break;
    }
    case 0x61: {                                    /* POPA, POPAD */
        if (lock) {
            undefined(c);
        }
        /* From the lowest address up, each register as it's read (a fault
         * leaves those loaded: the 386); POPAD on a 16-bit stack takes
         * ESP's top half from the ESP it skips
         */
        uint32_t sp = sp_get(c), n = o32 ? 4 : 2, esp_image = 0;
        for (int r = 7; r >= 0; r--) {
            uint32_t val = rdw(c, SS, (sp + (7 - r) * n) & sp_mask(c), OW);
            if (r != 4) {
                reg_set(c, r, val, OW);
            } else {
                esp_image = val;
            }
        }
        sp_set(c, (sp + 8 * n) & sp_mask(c));
        if (o32 && !stack32(c)) {
            ESP = (ESP & 0xFFFF) | (esp_image & 0xFFFF0000);
        }
        c->clk += 24;
        break;
    }
    case 0x62: {                                    /* BOUND */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        int32_t idx, lo, hi;
        if (o32) {
            idx = (int32_t)R32(m.reg);
            lo = (int32_t)rd32(c, m.seg, m.off);
            hi = (int32_t)rd32(c, m.seg, a32 ? m.off + 4 : (m.off + 4) & 0xFFFF);
        } else {
            idx = (int16_t)R16(m.reg);
            lo = (int16_t)rd16(c, m.seg, m.off);
            hi = (int16_t)rd16(c, m.seg, a32 ? m.off + 2 : (m.off + 2) & 0xFFFF);
        }
        if (idx < lo || idx > hi) {
            fault(c, 5);
        }
        c->clk += 10;
        break;
    }
    case 0x63:                                      /* ARPL: not in real mode */
        undefined(c);
    case 0x68:
        if (lock) {
            undefined(c);
        }
        push(c, fetchw(c, q, o32), o32);
        c->clk += 2;
        break;
    case 0x6A:
        if (lock) {
            undefined(c);
        }
        push(c, (uint32_t)(int32_t)(int8_t)fetch8(c, q), o32);
        c->clk += 2;
        break;
    case 0x69: case 0x6B: {                         /* IMUL r, r/m, imm */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        uint32_t a = get_rm(c, &m, OW);
        uint32_t b = op == 0x6B ? (uint32_t)(int32_t)(int8_t)fetch8(c, q) : fetchw(c, q, o32);
        reg_set(c, m.reg, imul2(c, a, b, OW), OW);
        c->clk += 12;
        break;
    }
    case 0x6C: case 0x6D: case 0x6E: case 0x6F:     /* INS, OUTS */
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        string_op(c, op, rep, so, (op & 1) ? OW : 0, a32);
        break;

    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        if (cond(c, op & 15)) {
            uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += 7;
        } else {
            c->clk += 3;
        }
        break;
    }

    case 0x80: case 0x81: case 0x82: case 0x83: {   /* group 1: ALU r/m, imm */
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        if (m.reg == 7) {
            if (lock) {
                undefined(c);
            }
        } else {
            lock_check(c, lock, &m);
        }
        uint32_t a = get_rm(c, &m, w);
        uint32_t b = op == 0x81 ? fetchw(c, q, o32) :
                     op == 0x83 ? (uint32_t)(int32_t)(int8_t)fetch8(c, q) & wmask[w] : fetch8(c, q);
        v = alu(c, m.reg, a, b, w);
        if (m.reg != 7) {
            set_rm(c, &m, v, w);
        }
        c->clk += m.mod == 3 ? 2 : 7;
        break;
    }
    case 0x84: case 0x85: {                         /* TEST */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        alu(c, 4, get_rm(c, &m, w), reg_get(c, m.reg, w), w);
        c->clk += 2;
        break;
    }
    case 0x86: case 0x87: {                         /* XCHG */
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        lock_check(c, lock, &m);
        v = get_rm(c, &m, w);
        set_rm(c, &m, reg_get(c, m.reg, w), w);
        reg_set(c, m.reg, v, w);
        c->clk += 3;
        break;
    }
    case 0x88: case 0x89: {                         /* MOV r/m, r */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        set_rm(c, &m, reg_get(c, m.reg, w), w);
        c->clk += 2;
        break;
    }
    case 0x8A: case 0x8B: {                         /* MOV r, r/m */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        reg_set(c, m.reg, get_rm(c, &m, w), w);
        c->clk += 4;
        break;
    }
    case 0x8C:                                      /* MOV r/m, sreg */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.reg > 5) {
            undefined(c);
        }
        if (m.mod == 3) {
            reg_set(c, m.rm, c->seg[m.reg].sel, OW);  /* (32 bits: zero-extended) */
        } else {
            wr16(c, m.seg, m.off, c->seg[m.reg].sel);
        }
        c->clk += 2;
        break;
    case 0x8D:                                      /* LEA */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, -1, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        reg_set(c, m.reg, m.off, OW);
        c->clk += 2;
        break;
    case 0x8E:                                      /* MOV sreg, r/m */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.reg == CS || m.reg > 5) {
            undefined(c);
        }
        load_seg(c, m.reg, (uint16_t)get_rm(c, &m, 1));
        if (m.reg == SS) {
            c->inhibit = true;
        }
        c->clk += 2;
        break;
    case 0x8F:                                      /* POP r/m */
        if (lock) {
            undefined(c);
        }
        {
            /* The pop first: the address with ESP after it (as the 386 does) */
            uint32_t sp = sp_get(c);
            v = rdw(c, SS, sp, OW);
            sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
            decode(c, q, &m, so, a32);
            if (m.reg != 0) {
                sp_set(c, sp);
                undefined(c);
            }
            set_rm(c, &m, v, OW);
        }
        c->clk += 5;
        break;
    case 0x90:
        if (lock) {
            undefined(c);
        }
        c->clk += 3;
        break;
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        if (lock) {
            undefined(c);
        }
        v = reg_get(c, op & 7, OW);
        reg_set(c, op & 7, reg_get(c, 0, OW), OW);
        reg_set(c, 0, v, OW);
        c->clk += 3;
        break;
    case 0x98:                                      /* CBW, CWDE */
        if (lock) {
            undefined(c);
        }
        if (o32) {
            EAX = (uint32_t)(int32_t)(int16_t)AX;
        } else {
            AX = (uint16_t)(int16_t)(int8_t)AL;
        }
        c->clk += 3;
        break;
    case 0x99:                                      /* CWD, CDQ */
        if (lock) {
            undefined(c);
        }
        if (o32) {
            EDX = (EAX & 0x80000000) ? 0xFFFFFFFF : 0;
        } else {
            DX = (AX & 0x8000) ? 0xFFFF : 0;
        }
        c->clk += 2;
        break;
    case 0x9A: {                                    /* CALL far */
        if (lock) {
            undefined(c);
        }
        uint32_t ip = fetchw(c, q, o32);
        uint16_t cs = fetch16(c, q);
        sync(c, q);
        uint16_t ocs = c->seg[CS].sel;
        uint32_t oip = c->eip;
        push(c, ocs, o32);
        push(c, oip, o32);
        far_jump(c, q, cs, ip);
        c->clk += 17;
        break;
    }
    case 0x9B:                                      /* WAIT */
        if (lock) {
            undefined(c);
        }
        if ((c->cr0 & (X86_CR0_MP | X86_CR0_TS)) == (X86_CR0_MP | X86_CR0_TS)) {
            fault(c, 7);
        }
        c->clk += 6;
        break;
    case 0x9C:                                      /* PUSHF, PUSHFD */
        if (lock) {
            undefined(c);
        }
        push(c, get_eflags(c), o32);
        c->clk += 4;
        break;
    case 0x9D:                                      /* POPF, POPFD */
        if (lock) {
            undefined(c);
        }
        v = pop(c, o32);
        set_eflags(c, v, 0x7FD5);
        c->clk += 5;
        break;
    case 0x9E:                                      /* SAHF */
        if (lock) {
            undefined(c);
        }
        materialize(c);
        c->eflags = (c->eflags & ~(uint32_t)(CF | PF | AF | ZF | SF)) | (AH & (CF | PF | AF | ZF | SF));
        c->clk += 3;
        break;
    case 0x9F:                                      /* LAHF */
        if (lock) {
            undefined(c);
        }
        AH = (uint8_t)get_eflags(c);
        c->clk += 2;
        break;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {   /* MOV AL/AX, moffs */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        uint32_t off = a32 ? fetch32(c, q) : fetch16(c, q);
        if (op & 2) {
            wrw(c, ds, off, reg_get(c, 0, w), w);
        } else {
            reg_set(c, 0, rdw(c, ds, off, w), w);
        }
        c->clk += 4;
        break;
    }
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        string_op(c, op, rep, so, (op & 1) ? OW : 0, a32);
        break;
    case 0xA8: case 0xA9: {                         /* TEST AL/AX, imm */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        alu(c, 4, reg_get(c, 0, w), w == 0 ? fetch8(c, q) : fetchw(c, q, o32), w);
        c->clk += 2;
        break;
    }
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        if (lock) {
            undefined(c);
        }
        R8(op & 7) = fetch8(c, q);
        c->clk += 2;
        break;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        if (lock) {
            undefined(c);
        }
        reg_set(c, op & 7, fetchw(c, q, o32), OW);
        c->clk += 2;
        break;
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {   /* shifts */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        unsigned n = op < 0xD0 ? fetch8(c, q) : op < 0xD2 ? 1 : R8(1);
        v = get_rm(c, &m, w);
        set_rm(c, &m, shift(c, m.reg, v, n, w), w);
        c->clk += 3;
        break;
    }
    case 0xC2: case 0xC3: {                         /* RET near */
        if (lock) {
            undefined(c);
        }
        uint16_t n = op == 0xC2 ? fetch16(c, q) : 0;
        uint32_t sp = sp_get(c);
        uint32_t ip = rdw(c, SS, sp, OW);
        if (!o32) {
            ip &= 0xFFFF;
        }
        jump(c, q, ip);
        sp_set(c, (sp + (o32 ? 4 : 2) + n) & sp_mask(c));
        c->clk += 10;
        break;
    }
    case 0xC4: case 0xC5: {                         /* LES, LDS */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        v = rdw(c, m.seg, m.off, OW);
        uint16_t sel = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
        load_seg(c, op == 0xC4 ? ES : DS, sel);
        reg_set(c, m.reg, v, OW);
        c->clk += 7;
        break;
    }
    case 0xC6: case 0xC7: {                         /* MOV r/m, imm */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        v = w == 0 ? fetch8(c, q) : fetchw(c, q, o32);
        if (m.reg != 0) {
            undefined(c);
        }
        set_rm(c, &m, v, w);
        c->clk += 2;
        break;
    }
    case 0xC8: {                                    /* ENTER */
        if (lock) {
            undefined(c);
        }
        uint16_t size = fetch16(c, q);
        uint8_t level = fetch8(c, q) & 31;
        const uint32_t n = o32 ? 4 : 2, mask = sp_mask(c);
        uint32_t sp = (sp_get(c) - n) & mask;
        wrw(c, SS, sp, reg_get(c, 5, OW), OW);
        uint32_t frame = sp;
        uint32_t bp = stack32(c) ? EBP : R16(5);
        for (int i = 1; i < level; i++) {
            bp = (bp - n) & mask;
            sp = (sp - n) & mask;
            wrw(c, SS, sp, rdw(c, SS, bp, OW), OW);
        }
        if (level) {
            sp = (sp - n) & mask;
            wrw(c, SS, sp, frame, OW);
        }
        sp = (sp - size) & mask;
        /* (the last write's faults first: nothing changed before them) */
        reg_set(c, 5, frame, OW);
        sp_set(c, sp);
        c->clk += 10;
        break;
    }
    case 0xC9: {                                    /* LEAVE */
        if (lock) {
            undefined(c);
        }
        uint32_t sp = stack32(c) ? EBP : R16(5);
        v = rdw(c, SS, sp, OW);
        sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
        reg_set(c, 5, v, OW);
        c->clk += 4;
        break;
    }
    case 0xCA: case 0xCB: {                         /* RET far */
        if (lock) {
            undefined(c);
        }
        uint16_t n = op == 0xCA ? fetch16(c, q) : 0;
        uint32_t sp = sp_get(c), sz = o32 ? 4 : 2;
        uint32_t ip = rdw(c, SS, sp, OW);
        uint16_t cs = (uint16_t)rdw(c, SS, (sp + sz) & sp_mask(c), OW);     /* (a doubleword's slot) */
        far_jump(c, q, cs, o32 ? ip : ip & 0xFFFF);
        sp_set(c, (sp + 2 * sz + n) & sp_mask(c));
        c->clk += 18;
        break;
    }
    case 0xCC:
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        interrupt(c, 3);
        c->clk += 33;
        break;
    case 0xCD: {
        if (lock) {
            undefined(c);
        }
        uint8_t n = fetch8(c, q);
        sync(c, q);
        interrupt(c, n);
        c->clk += 37;
        break;
    }
    case 0xCE:
        if (lock) {
            undefined(c);
        }
        if (get_of(c)) {
            sync(c, q);
            interrupt(c, 4);
            c->clk += 35;
        } else {
            c->clk += 3;
        }
        break;
    case 0xCF: {                                    /* IRET, IRETD */
        if (lock) {
            undefined(c);
        }
        uint32_t sp = sp_get(c), sz = o32 ? 4 : 2;
        uint32_t ip = rdw(c, SS, sp, OW);
        uint16_t cs = (uint16_t)rdw(c, SS, (sp + sz) & sp_mask(c), OW);
        uint32_t f = rdw(c, SS, (sp + 2 * sz) & sp_mask(c), OW);
        if (!o32) {
            ip &= 0xFFFF;
        }
        far_jump(c, q, cs, ip);
        sp_set(c, (sp + 3 * sz) & sp_mask(c));
        set_eflags(c, f, o32 ? 0x7FD5 | X86_RF : 0x7FD5);
        c->clk += 22;
        break;
    }
    case 0xD4: {                                    /* AAM */
        if (lock) {
            undefined(c);
        }
        uint8_t n = fetch8(c, q);
        if (n == 0) {
            /* Before the fault: SF, ZF and PF from AL >> 1, the others
             * clear (the 386EX, all 12 of the suite's cases)
             */
            set_szp(c, (uint32_t)AL >> 1, 0, 0, CF | AF | OF);
            div_error(c);
        }
        uint8_t al = AL;
        AH = (uint8_t)(al / n);
        AL = (uint8_t)(al % n);
        set_szp(c, AL, 0, 0, CF | AF | OF);
        c->clk += 17;
        break;
    }
    case 0xD5: {                                    /* AAD */
        if (lock) {
            undefined(c);
        }
        uint8_t n = fetch8(c, q);
        uint8_t r = (uint8_t)(AL + AH * n);
        alu(c, 0, AL, (uint8_t)(AH * n), 0);        /* (the flags of the addition) */
        AL = r;
        AH = 0;
        c->clk += 19;
        break;
    }
    case 0xD6:                                      /* SALC */
        if (lock) {
            undefined(c);
        }
        AL = get_cf(c) ? 0xFF : 0;
        c->clk += 2;
        break;
    case 0xD7:                                      /* XLAT */
        if (lock) {
            undefined(c);
        }
        AL = rd8(c, ds, a32 ? EBX + AL : (uint16_t)(R16(3) + AL));
        c->clk += 5;
        break;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        sync(c, q);
        esc_fpu(c, op, &m);
        break;
    case 0xE0: case 0xE1: case 0xE2: {              /* LOOPNZ LOOPZ LOOP */
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        uint32_t n;
        if (a32) {
            n = --ECX;
        } else {
            n = --CX;
        }
        bool z = op == 0xE2 ? true : (get_zf(c) == (op == 0xE1));
        if (n != 0 && z) {
            uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += 11;
        } else {
            c->clk += 4;
        }
        break;
    }
    case 0xE3: {                                    /* JCXZ, JECXZ */
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        if ((a32 ? ECX : CX) == 0) {
            uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += 9;
        } else {
            c->clk += 5;
        }
        break;
    }
    case 0xE4: case 0xE5: {                         /* IN imm */
        if (lock) {
            undefined(c);
        }
        uint8_t port = fetch8(c, q);
        sync(c, q);
        reg_set(c, 0, in_w(c, port, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += 12;
        break;
    }
    case 0xE6: case 0xE7: {                         /* OUT imm */
        if (lock) {
            undefined(c);
        }
        uint8_t port = fetch8(c, q);
        sync(c, q);
        out_w(c, port, reg_get(c, 0, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += 10;
        break;
    }
    case 0xE8: {                                    /* CALL near */
        if (lock) {
            undefined(c);
        }
        uint32_t d = fetchw(c, q, o32);
        uint32_t ret = EIP(q);
        uint32_t ip = ret + d;
        if (!o32) {
            ip &= 0xFFFF;
        }
        const x86_seg_t *g = &c->seg[CS];
        if (ip > g->rhi || ip < g->rlo) {
            fault(c, 13);
        }
        push(c, ret, o32);
        jump(c, q, ip);
        c->clk += 7;
        break;
    }
    case 0xE9: {                                    /* JMP near */
        if (lock) {
            undefined(c);
        }
        uint32_t d = fetchw(c, q, o32);
        uint32_t ip = EIP(q) + d;
        jump(c, q, o32 ? ip : ip & 0xFFFF);
        c->clk += 7;
        break;
    }
    case 0xEA: {                                    /* JMP far */
        if (lock) {
            undefined(c);
        }
        uint32_t ip = fetchw(c, q, o32);
        uint16_t cs = fetch16(c, q);
        sync(c, q);
        far_jump(c, q, cs, ip);
        c->clk += 12;
        break;
    }
    case 0xEB: {
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
        jump(c, q, o32 ? ip : ip & 0xFFFF);
        c->clk += 7;
        break;
    }
    case 0xEC: case 0xED:                           /* IN DX */
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        reg_set(c, 0, in_w(c, DX, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += 13;
        break;
    case 0xEE: case 0xEF:                           /* OUT DX */
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        out_w(c, DX, reg_get(c, 0, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += 11;
        break;
    case 0xF1:                                      /* ICEBP: interrupt 1 */
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        interrupt(c, 1);
        break;
    case 0xF4:                                      /* HLT */
        if (lock) {
            undefined(c);
        }
        c->halted = true;
        c->clk += 5;
        break;
    case 0xF5:
        if (lock) {
            undefined(c);
        }
        set_flag(c, CF, !get_cf(c));
        c->clk += 2;
        break;
    case 0xF6: case 0xF7: {                         /* group 3 */
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0: case 1:                             /* TEST r/m, imm */
            if (lock) {
                undefined(c);
            }
            v = get_rm(c, &m, w);
            alu(c, 4, v, w == 0 ? fetch8(c, q) : fetchw(c, q, o32), w);
            c->clk += 2;
            break;
        case 2:                                     /* NOT */
            lock_check(c, lock, &m);
            set_rm(c, &m, ~get_rm(c, &m, w) & wmask[w], w);
            c->clk += 2;
            break;
        case 3:                                     /* NEG */
            lock_check(c, lock, &m);
            v = get_rm(c, &m, w);
            set_rm(c, &m, alu(c, 5, 0, v, w), w);
            c->clk += 2;
            break;
        default:                                    /* MUL IMUL DIV IDIV */
            if (lock) {
                undefined(c);
            }
            muldiv(c, m.reg, get_rm(c, &m, w), w);
            c->clk += m.reg < 6 ? 12 + 4 * w : 14 + 8 * w;
            break;
        }
        break;
    }
    case 0xF8: if (lock) undefined(c); set_flag(c, CF, false); c->clk += 2; break;
    case 0xF9: if (lock) undefined(c); set_flag(c, CF, true); c->clk += 2; break;
    case 0xFA:
        if (lock) {
            undefined(c);
        }
        c->eflags &= ~(uint32_t)IF;
        c->clk += 3;
        break;
    case 0xFB:
        if (lock) {
            undefined(c);
        }
        if (!(c->eflags & IF)) {
            c->inhibit = true;
        }
        c->eflags |= IF;
        c->clk += 3;
        break;
    case 0xFC: if (lock) undefined(c); c->eflags &= ~(uint32_t)DF; c->clk += 2; break;
    case 0xFD: if (lock) undefined(c); c->eflags |= DF; c->clk += 2; break;
    case 0xFE:                                      /* group 4: INC, DEC r/m8; the BIOS trap */
        decode(c, q, &m, so, a32);
        if (m.reg == 7 && m.mod == 0 && m.rm == 0 && !a32) {
            uint8_t n = fetch8(c, q);
            uint32_t lin = (c->seg[CS].base + c->eip0) & c->addr_mask;
            if (lin >= c->trap_lo && lin < c->trap_hi && c->bus.trap) {
                sync(c, q);
                c->ip_set = true;           /* (EIP as the trap leaves it) */
                c->bus.trap(c->bus.ctx, c, n);
                c->clk += 20;
                break;
            }
            undefined(c);
        }
        if (m.reg > 1) {
            undefined(c);
        }
        lock_check(c, lock, &m);
        v = get_rm(c, &m, 0);
        set_rm(c, &m, m.reg == 0 ? inc(c, v, 0) : dec(c, v, 0), 0);
        c->clk += 2;
        break;
    case 0xFF:                                      /* group 5 */
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0: case 1:
            lock_check(c, lock, &m);
            v = get_rm(c, &m, OW);
            set_rm(c, &m, m.reg == 0 ? inc(c, v, OW) : dec(c, v, OW), OW);
            c->clk += 2;
            break;
        case 2: {                                   /* CALL near r/m */
            if (lock) {
                undefined(c);
            }
            uint32_t ip = get_rm(c, &m, OW);
            uint32_t ret = EIP(q);
            const x86_seg_t *g = &c->seg[CS];
            if (ip > g->rhi || ip < g->rlo) {
                fault(c, 13);
            }
            push(c, ret, o32);
            jump(c, q, ip);
            c->clk += 7;
            break;
        }
        case 3: {                                   /* CALL far m */
            if (lock || m.mod == 3) {
                undefined(c);
            }
            uint32_t ip = rdw(c, m.seg, m.off, OW);
            uint16_t cs = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
            sync(c, q);
            uint16_t ocs = c->seg[CS].sel;
            uint32_t oip = c->eip;
            push(c, ocs, o32);
            push(c, oip, o32);
            far_jump(c, q, cs, o32 ? ip : ip & 0xFFFF);
            c->clk += 22;
            break;
        }
        case 4:                                     /* JMP near r/m */
            if (lock) {
                undefined(c);
            }
            jump(c, q, get_rm(c, &m, OW));
            c->clk += 7;
            break;
        case 5: {                                   /* JMP far m */
            if (lock || m.mod == 3) {
                undefined(c);
            }
            uint32_t ip = rdw(c, m.seg, m.off, OW);
            uint16_t cs = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
            sync(c, q);
            far_jump(c, q, cs, o32 ? ip : ip & 0xFFFF);
            c->clk += 12;
            break;
        }
        case 6:                                     /* PUSH r/m */
            if (lock) {
                undefined(c);
            }
            push(c, get_rm(c, &m, OW), o32);
            c->clk += 5;
            break;
        default:
            undefined(c);
        }
        break;
    default:
        undefined(c);
    }
#undef ds
#undef OW
}

/* The two-byte opcodes */
static NOINLINE void op_0f(x86_t *c, code_t *q, int so, bool o32, bool a32, bool lock)
{
    modrm_t m;
    uint32_t v;
    const int OW = o32 ? 2 : 1;
    uint8_t op = fetch8(c, q);
    /* LOCK: only BTS, BTR, BTC (and group 8's) with memory */
    if (lock && !(op == 0xAB || op == 0xB3 || op == 0xBB || op == 0xBA)) {
        undefined(c);
    }
    switch (op) {
    case 0x00:                                      /* group 6: not in real mode */
        undefined(c);
    case 0x01:                                      /* group 7 */
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0: case 1: {                           /* SGDT, SIDT */
            if (m.mod == 3) {
                undefined(c);
            }
            uint32_t base = m.reg ? c->idtr.base : c->gdtr.base;
            uint16_t limit = m.reg ? c->idtr.limit : c->gdtr.limit;
            wr16(c, m.seg, m.off, limit);
            /* 16-bit operands: the base's top byte stored as 0 (the 386) */
            wr32(c, m.seg, a32 ? m.off + 2 : (m.off + 2) & 0xFFFF, o32 ? base : base & 0xFFFFFF);
            c->clk += 9;
            break;
        }
        case 2: case 3: {                           /* LGDT, LIDT */
            if (m.mod == 3) {
                undefined(c);
            }
            uint16_t limit = rd16(c, m.seg, m.off);
            uint32_t base = rd32(c, m.seg, a32 ? m.off + 2 : (m.off + 2) & 0xFFFF);
            if (!o32) {
                base &= 0xFFFFFF;
            }
            if (m.reg == 2) {
                c->gdtr.base = base;
                c->gdtr.limit = limit;
            } else {
                c->idtr.base = base;
                c->idtr.limit = limit;
            }
            c->clk += 11;
            break;
        }
        case 4:                                     /* SMSW */
            if (m.mod == 3) {
                reg_set(c, m.rm, o32 ? c->cr0 : (uint16_t)c->cr0, OW);
            } else {
                wr16(c, m.seg, m.off, (uint16_t)c->cr0);
            }
            c->clk += 2;
            break;
        case 6: {                                   /* LMSW: PE can't be cleared by it */
            uint16_t w = (uint16_t)get_rm(c, &m, 1);
            set_cr0(c, (c->cr0 & ~0xEu) | (w & 0xF) | (c->cr0 & X86_CR0_PE));
            c->clk += 10;
            break;
        }
        default:
            undefined(c);
        }
        break;
    case 0x02: case 0x03:                           /* LAR, LSL: not in real mode */
        undefined(c);
    case 0x06:                                      /* CLTS */
        c->cr0 &= ~(uint32_t)X86_CR0_TS;
        c->clk += 5;
        break;
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x26: {   /* MOV CRn/DRn/TRn */
        uint8_t b = fetch8(c, q);
        int reg = (b >> 3) & 7, rm = b & 7;      /* (the mod bits ignored: always registers) */
        switch (op) {
        case 0x20:
            switch (reg) {
            case 0: R32(rm) = c->cr0; break;
            case 2: R32(rm) = c->cr2; break;
            case 3: R32(rm) = c->cr3; break;
            default: undefined(c);
            }
            break;
        case 0x22:
            switch (reg) {
            case 0: set_cr0(c, R32(rm)); break;
            case 2: c->cr2 = R32(rm); break;
            case 3: c->cr3 = R32(rm); break;
            default: undefined(c);
            }
            break;
        case 0x21:
            if (reg == 4 || reg == 5) {
                reg += 2;           /* (DR4, DR5: DR6, DR7) */
            }
            R32(rm) = c->dr[reg];
            break;
        case 0x23:
            if (reg == 4 || reg == 5) {
                reg += 2;
            }
            c->dr[reg] = R32(rm);
            break;
        case 0x24:
            if (reg < 6) {
                undefined(c);
            }
            R32(rm) = c->tr67[reg - 6];
            break;
        default:
            if (reg < 6) {
                undefined(c);
            }
            c->tr67[reg - 6] = R32(rm);
            break;
        }
        c->clk += 6;
        break;
    }
    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
        uint32_t d = o32 ? fetch32(c, q) : (uint32_t)(int32_t)(int16_t)fetch16(c, q);
        if (cond(c, op & 15)) {
            uint32_t ip = EIP(q) + d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += 7;
        } else {
            c->clk += 3;
        }
        break;
    }
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F:
        decode(c, q, &m, so, a32);
        set_rm(c, &m, cond(c, op & 15) ? 1 : 0, 0);
        c->clk += 4;
        break;
    case 0xA0: case 0xA8:                           /* PUSH FS, GS */
        push_sreg(c, c->seg[op == 0xA0 ? FS : GS].sel, o32);
        c->clk += 2;
        break;
    case 0xA1: case 0xA9: {                         /* POP FS, GS */
        uint32_t sp = sp_get(c);
        uint16_t sel = rd16(c, SS, sp);
        load_seg(c, op == 0xA1 ? FS : GS, sel);
        sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
        c->clk += 7;
        break;
    }
    case 0xA3: case 0xAB: case 0xB3: case 0xBB:    /* BT BTS BTR BTC r/m, r */
        decode(c, q, &m, so, a32);
        if (op != 0xA3) {
            lock_check(c, lock, &m);
        }
        bit_op(c, &m, op == 0xA3 ? 4 : op == 0xAB ? 5 : op == 0xB3 ? 6 : 7, R32(m.reg), false, OW, a32);
        c->clk += 6;
        break;
    case 0xBA:                                      /* group 8: BT* r/m, imm8 */
        decode(c, q, &m, so, a32);
        if (m.reg < 4) {
            undefined(c);
        }
        if (m.reg == 4 ? lock : (lock && m.mod == 3)) {
            undefined(c);
        }
        v = fetch8(c, q);
        bit_op(c, &m, m.reg, v, true, OW, a32);
        c->clk += 6;
        break;
    case 0xA4: case 0xA5: case 0xAC: case 0xAD: {   /* SHLD, SHRD */
        decode(c, q, &m, so, a32);
        unsigned n = (op & 1) ? R8(1) : fetch8(c, q);
        v = get_rm(c, &m, OW);
        set_rm(c, &m, shiftd(c, op < 0xA8, v, R32(m.reg), n, OW), OW);
        c->clk += 3;
        break;
    }
    case 0xAF:                                      /* IMUL r, r/m */
        decode(c, q, &m, so, a32);
        reg_set(c, m.reg, imul2(c, reg_get(c, m.reg, OW), get_rm(c, &m, OW), OW), OW);
        c->clk += 12;
        break;
    case 0xB2: case 0xB4: case 0xB5: {              /* LSS, LFS, LGS */
        decode(c, q, &m, so, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        v = rdw(c, m.seg, m.off, OW);
        uint16_t sel = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
        load_seg(c, op == 0xB2 ? SS : op == 0xB4 ? FS : GS, sel);
        reg_set(c, m.reg, v, OW);
        if (op == 0xB2) {
            c->inhibit = true;
        }
        c->clk += 7;
        break;
    }
    case 0xB6: case 0xB7: case 0xBE: case 0xBF: {   /* MOVZX, MOVSX */
        decode(c, q, &m, so, a32);
        const int sw = op & 1;      /* the source: byte or word */
        v = get_rm(c, &m, sw);
        if (op >= 0xBE) {
            v = sw ? (uint32_t)(int32_t)(int16_t)v : (uint32_t)(int32_t)(int8_t)v;
        }
        reg_set(c, m.reg, v, OW);
        c->clk += 3;
        break;
    }
    case 0xBC: case 0xBD: {                         /* BSF, BSR */
        decode(c, q, &m, so, a32);
        v = get_rm(c, &m, OW);
        materialize(c);
        if (v == 0) {
            c->eflags |= ZF;        /* (the destination as it was) */
        } else {
            c->eflags &= ~(uint32_t)ZF;
            reg_set(c, m.reg, op == 0xBC ? (uint32_t)__builtin_ctz(v) : 31u - (uint32_t)__builtin_clz(v), OW);
        }
        c->clk += 10;
        break;
    }
    default:
        undefined(c);
    }
}

/* One instruction from q (at EIP): EIP past it at the end, unless it set it */
static INLINE void execute(x86_t *c, code_t *q)
{
    const uint32_t ip = EIP(q);
    c->eip0 = ip;
    c->esp0 = ESP;
    c->ip_set = false;
    execute_op(c, q);
    if (LIKELY(!c->ip_set)) {
        c->eip = EIP(q);
    }
}

/* ---- Running ---- */

static void take_interrupt(x86_t *c)
{
    c->halted = false;
    c->eip0 = c->eip;
    c->esp0 = ESP;
    c->ext = true;
    if (c->nmi) {
        c->nmi = false;
        interrupt(c, 2);
        c->clk += 50;
    } else {
        uint8_t vector = c->bus.inta(c->bus.ctx);
        interrupt(c, vector);
        c->clk += 61;
    }
    c->ext = false;
}

/* A fault left the instruction: back to its start and ESP, then its
 * interrupt; a fault while taking it the double fault, a third a shutdown
 */
static void deliver_fault(x86_t *c)
{
    c->eip = c->eip0;
    ESP = c->esp0;
    int vector = c->fault_vector;
    if (c->faulting >= 2) {
        c->faulting = 0;
        c->ext = false;
        if (c->bus.shutdown) {
            c->bus.shutdown(c->bus.ctx, c);
        } else {
            c->stuck = true;
            c->halted = true;
        }
        return;
    }
    if (c->faulting == 1) {
        vector = 8;
    }
    c->faulting++;
    c->ext = true;
    interrupt(c, (uint8_t)vector);
    c->ext = false;
    c->faulting = 0;
}

#if EMUDBG_ENABLED
#define DEBUGGER_ON(c)  ((c)->dbg_map != NULL)
#else
#define DEBUGGER_ON(c)  0
#endif

static INLINE void run_body(x86_t *c)
{
    code_t q;
    uint32_t n = 0;
    code_start(c, &q, c->eip);
    while (LIKELY(c->clk < c->budget)) {
        bool trace = false;
        if (UNLIKELY(c->lines | (c->eflags & TF) | DEBUGGER_ON(c))) {
            if (c->inhibit) {
                c->inhibit = false;
            } else if ((c->nmi || (c->intr && (c->eflags & IF))) && !c->stuck) {
                take_interrupt(c);
                n++;
                code_start(c, &q, c->eip);
                continue;
            }
            if (c->halted) {
                c->clk = c->budget;
                break;
            }
#if EMUDBG_ENABLED
            if (c->dbg_map != NULL) {
                uint32_t lin = (c->seg[CS].base + c->eip) & c->addr_mask;
                if (emudbg_map24(c->dbg_map, lin)) {
                    emudbg_hit((emudbg_cpu_t *)c->dbg, lin);
                    code_start(c, &q, c->eip);
                }
            }
#endif
            trace = c->eflags & TF;
        }
#ifdef X86_HOST_HOOK
        x86_host_hook(c);
#endif
        execute(c, &q);
        n++;
        if (UNLIKELY(trace) && !c->inhibit) {
            c->eip0 = c->eip;
            c->esp0 = ESP;
            interrupt(c, 1);
            c->clk += 50;
            n++;
        }
        if (UNLIKELY(c->resync)) {
            code_start(c, &q, c->eip);
        }
    }
    c->insns += n;
}

/* (Not X86_HOT: beside the 286's loop it overflows the P4's internal RAM;
 * the speed step decides what of it goes there)
 */
static NOINLINE void run_386(x86_t *c)
{
    run_body(c);
}

int32_t x386_run(x86_t *c, int32_t clocks)
{
    c->budget = clocks;
    c->clk = 0;
    c->in_run = true;
    if (setjmp(c->fault_jmp)) {
        deliver_fault(c);
        c->insns++;
    }
    run_386(c);
    c->in_run = false;
    int32_t ran = c->clk;
    c->cycles += (uint64_t)ran;
    c->clk = c->budget = 0;
    return ran;
}

static NOINLINE void step_one(x86_t *c)
{
    code_t q;
    code_start(c, &q, c->eip);
    execute(c, &q);
}

int32_t x386_step(x86_t *c)
{
    c->clk = c->budget = 0;
    c->single = true;
    c->in_run = true;
    if (setjmp(c->fault_jmp)) {
        deliver_fault(c);
    } else {
        step_one(c);
    }
    int32_t t = c->clk;
    c->single = false;
    c->in_run = false;
    c->clk = 0;
    c->cycles += (uint64_t)t;
    c->insns++;
    return t;
}

/* ---- Outside ---- */

void x386_reset(x86_t *c)
{
    for (int s = 0; s < 6; s++) {
        x86_seg_t *g = &c->seg[s];
        g->sel = 0;
        g->base = 0;
        g->rlo = g->wlo = 0;
        g->rhi = g->whi = 0xFFFF;
        g->access = 0x93;
        g->big = false;
        seg_stale(g);
    }
    c->seg[CS].sel = 0xF000;
    c->seg[CS].base = 0xFFFF0000;
    c->eip = 0xFFF0;
    c->eflags = 0x0002;
    c->lf_op = 0;
    c->cr0 = 0x7FFFFFE0 | X86_CR0_ET;
    c->cr2 = c->cr3 = 0;
    memset(c->dr, 0, sizeof(c->dr));
    c->dr[6] = 0xFFFF0FF0;
    c->dr[7] = 0x400;
    /* DX after reset: the component and revision (a 386DX D1: 0308; SX 2308) */
    EDX = c->model == X86_80386SX ? 0x2308 : 0x0308;
}

void x386_load_seg(x86_t *c, int s, uint16_t sel)
{
    load_seg(c, s, sel);
}

void x386_flush(x86_t *c)
{
    c->win_n = 0;
    c->resync = true;
    for (int s = 0; s < 6; s++) {
        seg_stale(&c->seg[s]);
    }
}

uint32_t x386_read32(x86_t *c, uint32_t addr)
{
    return mem_rd32(c, addr);
}

void x386_write32(x86_t *c, uint32_t addr, uint32_t v)
{
    mem_wr32(c, addr, v);
}

#endif

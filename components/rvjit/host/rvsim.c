/* The host's runner of translated code (from esp32sgi's components/mips/
 * test/rvsim.c, itself from esp32ami's): an RV32IM interpreter for the code
 * a translating core writes, so the host checks the very code the board
 * runs. A jump out of every code arena (rvsim_arena(): up to four, one a
 * translator) is a call of the host function at that address (a0-a3 in, a0
 * out; the caller-saved registers come back as garbage, as a callee may
 * leave them). Every address the code uses must fit in 32 bits: the build
 * is not position independent (code and globals low) and the heap stays in
 * brk's low memory (low_heap()). RVSIM_CALLS=1 in the environment counts
 * the host calls by function, printed at exit (addresses: name them with
 * the binary's nm).
 */
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CALL_SLOTS  128
static bool s_count_calls;
static struct { uint32_t fn; uint64_t n; } s_call[CALL_SLOTS];

static void print_calls(void)
{
    uint64_t total = 0;
    for (int i = 0; i < CALL_SLOTS; i++) {
        total += s_call[i].n;
    }
    for (;;) {                              /* (the commonest first) */
        int best = -1;
        for (int i = 0; i < CALL_SLOTS; i++) {
            if (s_call[i].n && (best < 0 || s_call[i].n > s_call[best].n)) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        fprintf(stderr, "rvsim call %08x %12llu %5.1f%%\n", (unsigned)s_call[best].fn,
                (unsigned long long)s_call[best].n, total ? 100.0 * (double)s_call[best].n / (double)total : 0.0);
        s_call[best].n = 0;
    }
}

static void count_call(uint32_t fn)
{
    unsigned i = (fn >> 2) % CALL_SLOTS;
    for (unsigned k = 0; k < CALL_SLOTS; k++, i = (i + 1) % CALL_SLOTS) {
        if (s_call[i].fn == fn || !s_call[i].n) {
            s_call[i].fn = fn;
            s_call[i].n++;
            return;
        }
    }
}

__attribute__((constructor)) static void low_heap(void)
{
    mallopt(M_MMAP_MAX, 0);
    const char *e = getenv("RVSIM_CALLS");
    if (e && *e && *e != '0') {
        s_count_calls = true;
        atexit(print_calls);
    }
}

#define ARENAS  4
static uint32_t s_lo[ARENAS], s_hi[ARENAS];  /* the code arenas */
static int s_arenas;
static uint32_t s_stack[4096];
uint64_t rvsim_steps, rvsim_calls;          /* (instructions run in the arenas, host calls) */

/* A translator's code arena (base already given: its new size) */
void rvsim_arena(const void *base, size_t size)
{
    uint32_t lo = (uint32_t)(uintptr_t)base;
    int i = 0;
    while (i < s_arenas && s_lo[i] != lo) {
        i++;
    }
    if (i == ARENAS) {
        fprintf(stderr, "rvsim: more than %d code arenas\n", ARENAS);
        abort();
    }
    s_lo[i] = lo;
    s_hi[i] = lo + (uint32_t)size;
    if (i == s_arenas) {
        s_arenas++;
    }
}

static inline bool in_arena(uint32_t pc)
{
    for (int i = 0; i < s_arenas; i++) {
        if (pc >= s_lo[i] && pc < s_hi[i]) {
            return true;
        }
    }
    return false;
}

static inline uint32_t rd32(uint32_t a)
{
    uint32_t v;
    memcpy(&v, (const void *)(uintptr_t)a, 4);
    return v;
}

static __attribute__((noreturn)) void bad(uint32_t pc, uint32_t w)
{
    fprintf(stderr, "rvsim: bad instruction %08x at %08x\n", w, pc);
    abort();
}

typedef uint64_t (*host_fn)(uint64_t, uint64_t, uint64_t, uint64_t);

/* Runs the function at entry with a0 and a1; its a0 */
uint32_t rvsim_call2(uint32_t entry, uint32_t a0, uint32_t a1)
{
    uint32_t x[32] = { 0 };
    x[10] = a0;
    x[11] = a1;
    x[2] = (uint32_t)(uintptr_t)&s_stack[4096];
    x[1] = 0;                               /* (a return to 0: back here) */
    uint32_t pc = entry;
    for (;;) {
        if (!in_arena(pc)) {
            if (pc == 0) {
                return x[10];
            }
            /* a host function, then back to the return address */
            rvsim_calls++;
            if (s_count_calls) {
                count_call(pc);
            }
            uint32_t r = (uint32_t)((host_fn)(uintptr_t)pc)(x[10], x[11], x[12], x[13]);
            static const int clobber[] = { 5, 6, 7, 11, 12, 13, 14, 15, 16, 17, 28, 29, 30, 31 };
            for (unsigned i = 0; i < sizeof(clobber) / sizeof(clobber[0]); i++) {
                x[clobber[i]] = 0xDEADBEEFu ^ (uint32_t)i;
            }
            x[10] = r;
            pc = x[1];
            continue;
        }
        rvsim_steps++;
        uint32_t w = rd32(pc), op = w & 0x7F, rd = (w >> 7) & 31, f3 = (w >> 12) & 7;
        uint32_t rs1 = (w >> 15) & 31, rs2 = (w >> 20) & 31, f7 = w >> 25;
        uint32_t a = x[rs1], b = x[rs2];
        int32_t ii = (int32_t)w >> 20;
        uint32_t next = pc + 4, v = 0;
        int wr = 1;
        switch (op) {
        case 0x37:                          /* LUI */
            v = w & 0xFFFFF000;
            break;
        case 0x17:                          /* AUIPC */
            v = pc + (w & 0xFFFFF000);
            break;
        case 0x6F: {                        /* JAL */
            int32_t off = (int32_t)(((w >> 31) & 1) << 20 | ((w >> 12) & 0xFF) << 12 | ((w >> 20) & 1) << 11 |
                                    ((w >> 21) & 0x3FF) << 1);
            off = off << 11 >> 11;
            v = pc + 4;
            next = pc + (uint32_t)off;
            break;
        }
        case 0x67:                          /* JALR */
            v = pc + 4;
            next = (a + (uint32_t)ii) & ~1u;
            break;
        case 0x63: {                        /* branches */
            int32_t off = (int32_t)(((w >> 31) & 1) << 12 | ((w >> 7) & 1) << 11 | ((w >> 25) & 0x3F) << 5 |
                                    ((w >> 8) & 0xF) << 1);
            off = off << 19 >> 19;
            bool t;
            switch (f3) {
            case 0: t = a == b; break;
            case 1: t = a != b; break;
            case 4: t = (int32_t)a < (int32_t)b; break;
            case 5: t = (int32_t)a >= (int32_t)b; break;
            case 6: t = a < b; break;
            case 7: t = a >= b; break;
            default: bad(pc, w);
            }
            if (t) {
                next = pc + (uint32_t)off;
            }
            wr = 0;
            break;
        }
        case 0x03: {                        /* loads */
            const void *m = (const void *)(uintptr_t)(a + (uint32_t)ii);
            switch (f3) {
            case 0: v = (uint32_t)(int32_t)*(const int8_t *)m; break;
            case 1: { int16_t h; memcpy(&h, m, 2); v = (uint32_t)(int32_t)h; break; }
            case 2: memcpy(&v, m, 4); break;
            case 4: v = *(const uint8_t *)m; break;
            case 5: { uint16_t h; memcpy(&h, m, 2); v = h; break; }
            default: bad(pc, w);
            }
            break;
        }
        case 0x23: {                        /* stores */
            int32_t off = (int32_t)(((w >> 25) << 5) | ((w >> 7) & 31)) << 20 >> 20;
            void *m = (void *)(uintptr_t)(a + (uint32_t)off);
            switch (f3) {
            case 0: *(uint8_t *)m = (uint8_t)b; break;
            case 1: { uint16_t h = (uint16_t)b; memcpy(m, &h, 2); break; }
            case 2: memcpy(m, &b, 4); break;
            default: bad(pc, w);
            }
            wr = 0;
            break;
        }
        case 0x13:                          /* immediate arithmetic */
            switch (f3) {
            case 0: v = a + (uint32_t)ii; break;
            case 1: v = a << (rs2 & 31); break;
            case 2: v = (int32_t)a < ii; break;
            case 3: v = a < (uint32_t)ii; break;
            case 4: v = a ^ (uint32_t)ii; break;
            case 5: v = (w >> 30) & 1 ? (uint32_t)((int32_t)a >> (rs2 & 31)) : a >> (rs2 & 31); break;
            case 6: v = a | (uint32_t)ii; break;
            case 7: v = a & (uint32_t)ii; break;
            }
            break;
        case 0x33:                          /* register arithmetic */
            if (f7 == 1) {
                switch (f3) {
                case 0: v = a * b; break;
                case 1: v = (uint32_t)(((int64_t)(int32_t)a * (int64_t)(int32_t)b) >> 32); break;
                case 2: v = (uint32_t)(((int64_t)(int32_t)a * (int64_t)(uint64_t)b) >> 32); break;
                case 3: v = (uint32_t)(((uint64_t)a * (uint64_t)b) >> 32); break;
                case 4: v = b == 0 ? 0xFFFFFFFFu : (a == 0x80000000u && b == 0xFFFFFFFFu) ? a
                          : (uint32_t)((int32_t)a / (int32_t)b); break;
                case 5: v = b == 0 ? 0xFFFFFFFFu : a / b; break;
                case 6: v = b == 0 ? a : (a == 0x80000000u && b == 0xFFFFFFFFu) ? 0
                          : (uint32_t)((int32_t)a % (int32_t)b); break;
                case 7: v = b == 0 ? a : a % b; break;
                }
            } else {
                switch (f3) {
                case 0: v = f7 ? a - b : a + b; break;
                case 1: v = a << (b & 31); break;
                case 2: v = (int32_t)a < (int32_t)b; break;
                case 3: v = a < b; break;
                case 4: v = a ^ b; break;
                case 5: v = f7 ? (uint32_t)((int32_t)a >> (b & 31)) : a >> (b & 31); break;
                case 6: v = a | b; break;
                case 7: v = a & b; break;
                }
            }
            break;
        default:
            bad(pc, w);
        }
        if (wr && rd) {
            x[rd] = v;
        }
        pc = next;
    }
}

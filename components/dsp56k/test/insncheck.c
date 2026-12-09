/*
 * insncheck: one instruction the run's short way (dsp56k_fast_step(): its
 * decoded form) against dsp56k_step() (execute(), the reference: what
 * programs.py and SIM56000 check), word by word: random words (an
 * extension word after), random registers, modes, wait states and memory;
 * nothing that would interrupt. The whole state and memory must agree.
 *
 *   insncheck [words [seed]]
 *
 * Built with DSP56K_JIT (insncheck_jit): each word in the internal P: RAM,
 * run by the translator as a block of its own (dsp56k_jit_step(); a word it
 * won't take by dsp56k_fast_step()).
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsp56k.h"

typedef struct {
    dsp56k_t d;
    uint32_t x[65536], y[65536], p[65536];
} inst_t;

static inst_t s_a, s_b;
static uint64_t s_rng;

static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 7;
    s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 16);
}

/* A machine around the core: zeroed memory, random words where the program
 * may look (near the registers' addresses, the internal memories) */
static void fresh(inst_t *s)
{
    dsp56k_t *d = &s->d;
    dsp56k_init(d, NULL);
    dsp56k_map(d, DSP56K_X, 0, 65536, s->x);
    dsp56k_map(d, DSP56K_Y, 0, 65536, s->y);
    dsp56k_map(d, DSP56K_P, 0, 65536, s->p);
    dsp56k_set_reset(d, false, 0);
}

static void state(inst_t *s, uint64_t seed)
{
    s_rng = seed * 0x9E3779B97F4A7C15ull | 1;
    for (int i = 0; i < 4; i++) {
        rnd();
    }
    dsp56k_t *d = &s->d;
    d->a.v = (int64_t)((uint64_t)rnd() << 40 | (uint64_t)rnd() << 8) & ~(int64_t)0xFF;
    d->b.v = (int64_t)((uint64_t)rnd() << 40 | (uint64_t)rnd() << 8) & ~(int64_t)0xFF;
    if (rnd() % 4 == 0) {
        d->a.v = (int64_t)((uint64_t)(int64_t)(int8_t)rnd() << 56 | ((uint64_t)d->a.v & 0x00FFFFFFFFFFFFFFull));
    }
    d->x0 = (int32_t)(rnd() << 8) >> 8;
    d->x1 = (int32_t)(rnd() << 8) >> 8;
    d->y0 = (int32_t)(rnd() << 8) >> 8;
    d->y1 = (int32_t)(rnd() << 8) >> 8;
    for (int i = 0; i < 8; i++) {
        d->r[i] = (uint16_t)(rnd() % 3 ? rnd() & 0x3FF : rnd());
#ifdef DSP56K_JIT
        if (rnd() % 2) {
            d->r[i] &= 0xFF;                            /* (the internal memories: the translator's own way) */
        }
#endif
        d->n[i] = (uint16_t)(rnd() % 3 ? rnd() % 16 : rnd());
        unsigned k = rnd() % 8;
        d->m[i] = k < 4 ? 0xFFFF : k == 4 ? 0 : (uint16_t)(rnd() % 3 ? rnd() % 256 : rnd());
    }
#ifdef DSP56K_JIT
    if (rnd() % 4 == 0) {                               /* (exact halves for the rounding: rare at random) */
        static const uint32_t halves[4] = { 0x80000000u, 0x40000000u, 0xC0000000u, 0 };
        d->a.lo = halves[rnd() % 4];
        d->b.lo = halves[rnd() % 4];
        d->a.hi ^= (int32_t)(rnd() % 2);
        d->b.hi ^= (int32_t)(rnd() % 2);
        if (rnd() % 2) {
            d->x0 = d->y0 = 0;
        } else {
            d->x1 = d->y1 = 0;
        }
    }
#endif
    d->sr = (uint16_t)((rnd() & 0x00FF) | (rnd() % 3) << 10 | 0x0300);   /* the CCR, scaling, mask 3 */
    d->scale = (uint8_t)((d->sr >> 10) & 3);
    d->omr = (uint8_t)(rnd() % 4 == 0 ? 0x04 : 0);      /* sometimes the data ROMs */
    d->la = (uint16_t)rnd();
    d->lc = (uint16_t)rnd();
    d->sp = (uint8_t)(rnd() % 8);
    for (int i = 1; i < 16; i++) {
        d->ssh[i] = (uint16_t)rnd();
        d->ssl[i] = (uint16_t)rnd();
    }
    if (rnd() % 3 == 0) {
        dsp56k_set_bcr(d, (uint16_t)rnd());
    }
    dsp56k_map(d, DSP56K_X, 0, 0, NULL);                /* (the pages for the OMR) */
    /* memory where the registers point, and the internal memories */
    for (int i = 0; i < 256; i++) {
        dsp56k_poke(d, DSP56K_X, (uint16_t)i, rnd() & 0xFFFFFF);
        dsp56k_poke(d, DSP56K_Y, (uint16_t)i, rnd() & 0xFFFFFF);
    }
    for (int k = 0; k < 8; k++) {
        for (int j = -4; j <= 4; j++) {
            uint16_t a = (uint16_t)(d->r[k] + j);
            if (a < 0xFFC0) {
                s->x[a] = rnd() & 0xFFFFFF;
                s->y[a] = rnd() & 0xFFFFFF;
            }
        }
    }
#ifdef DSP56K_JIT
    d->pc = (uint16_t)(0x0100 + rnd() % 0xFE);         /* (the internal P: RAM: the translator's) */
#else
    d->pc = (uint16_t)(0x0200 + rnd() % 0x100);
#endif
    uint32_t w = rnd() & 0xFFFFFF;
    unsigned kind = rnd() % 8;
    if (kind < 4) {
        w |= 0x100000 + (rnd() % 15) * 0x100000;        /* (parallel moves more often) */
        w &= 0xFFFFFF;
    } else if (kind == 4) {
        w &= 0x0FFFFF;                                  /* (and the rest: MOVEC, MOVEP, the bit instructions) */
    } else if (kind == 5 && rnd() % 2) {                /* (MOVEC with M0-M7: #xx, ea, aa, a register) */
        static const uint32_t form[4] = { 0x0500A0, 0x054020, 0x050020, 0x0440A0 };
        unsigned f = rnd() % 4;
        w = form[f] | (w & (f == 0 ? 0xFF07u : f == 3 ? 0xBF07u : 0xBF47u));
    }
    if (rnd() % 4 == 0) {                               /* (an absolute or immediate ea: rare at random) */
        w = (w & ~0x7F00u) | 0x4000u | (rnd() % 2 ? 0x3000u : 0x3400u);
    }
    s->p[d->pc] = w;
    s->p[(uint16_t)(d->pc + 1)] = rnd() % 2 ? rnd() & 0xFFFF : rnd() & 0xFFFFFF;
#ifdef DSP56K_JIT
    d->pram[d->pc] = s->p[d->pc];                       /* (internal: the same words there) */
    d->pram[d->pc + 1] = s->p[(uint16_t)(d->pc + 1)];
#endif
}

/* The wait-state tables as kept, against tables built afresh from the OMR
 * and BCR now (nothing else reads them independently) */
static bool tables_stale(const dsp56k_t *d)
{
    static dsp56k_t t;
    t = *d;
    dsp56k_set_bcr(&t, t.bcr);
    return memcmp(t.dws, d->dws, sizeof(t.dws)) || memcmp(t.fws, d->fws, sizeof(t.fws)) || memcmp(t.pa, d->pa, sizeof(t.pa));
}

static const char *differs(void)
{
    static dsp56k_t a, b;
    a = s_a.d;
    b = s_b.d;
    size_t lo = offsetof(dsp56k_t, fpage), hi = offsetof(dsp56k_t, bus) + sizeof(a.bus);
    memset((char *)&a + lo, 0, hi - lo);
    memset((char *)&b + lo, 0, hi - lo);
    a.attn = b.attn = false;
    a.cyc = b.cyc = 0;                                  /* (an instruction's own: the translator's don't keep it) */
    a.reference = b.reference = false;                  /* (the reference's own flag) */
    a.ops = b.ops = NULL;                               /* (the decoded words: each run's own) */
    a.ops_mask = b.ops_mask = 0;
    memset(a.ops_own, 0, sizeof(a.ops_own));
    memset(b.ops_own, 0, sizeof(b.ops_own));
    memset(a.vec_w, 0, sizeof(a.vec_w));
    memset(b.vec_w, 0, sizeof(b.vec_w));
    memset(a.vec_n, 0, sizeof(a.vec_n));
    memset(b.vec_n, 0, sizeof(b.vec_n));
    if (tables_stale(&s_b.d)) {
        return "the wait-state tables";
    }
    if (memcmp(&a, &b, sizeof(a))) {
        static char why[96];
        const char *pa = (const char *)&a, *pb = (const char *)&b;
        size_t k = 0;
        while (pa[k] == pb[k]) {
            k++;
        }
        k &= ~(size_t)3;
        uint32_t va, vb;
        memcpy(&va, pa + k, 4);
        memcpy(&vb, pb + k, 4);
        snprintf(why, sizeof(why), "state at byte %zu: %08X ref %08X", k, vb, va);
        return why;
    }
    if (memcmp(s_a.x, s_b.x, sizeof(s_a.x))) return "X memory";
    if (memcmp(s_a.y, s_b.y, sizeof(s_a.y))) return "Y memory";
    if (memcmp(s_a.p, s_b.p, sizeof(s_a.p))) return "P memory";
    return NULL;
}

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 100000;
    uint64_t seed0 = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    long bad = 0;
#ifdef DSP56K_JIT
    long helped = 0;
#endif
    static dsp56k_t pa, pb;                             /* (each core as made: copied back for each word) */
    fresh(&s_a);
    fresh(&s_b);
    static uint32_t ops[DSP56K_OPS_FULL];
    dsp56k_set_ops(&s_b.d, ops);                        /* (a machine's full table) */
#ifdef DSP56K_JIT
    if (!dsp56k_jit_init(&s_b.d, malloc(dsp56k_jit_state_bytes()), aligned_alloc(128, 1u << 20), 1u << 20)) {
        printf("insncheck: the translator didn't start\n");
        return 1;
    }
#endif
    pa = s_a.d;
    pb = s_b.d;
    for (long k = 0; k < n; k++) {
        uint64_t seed = seed0 + (uint64_t)k;
        s_a.d = pa;                                     /* (the memories stay: both get the same words) */
        s_b.d = pb;
        state(&s_a, seed);
        state(&s_b, seed);
        s_a.d.reference = true;                         /* (execute(): the reference) */
        uint32_t w = s_a.p[s_a.d.pc];
        if (getenv("INSNCHECK_DEBUG")) {                /* (before: the registers moves use) */
            dsp56k_t *d = &s_b.d;
            for (int i = 0; i < 8; i++) {
                printf("  R%d %04X N%d %04X M%d %04X  X:%04X %06X Y:%04X %06X\n", i, d->r[i], i, d->n[i], i,
                       d->m[i], d->r[i], dsp56k_peek(d, DSP56K_X, d->r[i]), d->r[i], dsp56k_peek(d, DSP56K_Y, d->r[i]));
            }
            printf("  OMR %02X SR %04X BCR %04X A %016llX B %016llX X %08X %08X Y %08X %08X\n", d->omr, d->sr, d->bcr,
                   (unsigned long long)d->a.v, (unsigned long long)d->b.v, d->x1, d->x0, d->y1, d->y0);
        }
        dsp56k_step(&s_a.d);
#ifdef DSP56K_JIT
        if (dsp56k_jit_step(&s_b.d) < 0) {
            dsp56k_fast_step(&s_b.d);
            helped++;
        }
#else
        dsp56k_fast_step(&s_b.d);
#endif
        const char *why = differs();
        if (why) {
            memcpy(s_b.x, s_a.x, sizeof(s_a.x));        /* (the same again for the next) */
            memcpy(s_b.y, s_a.y, sizeof(s_a.y));
            memcpy(s_b.p, s_a.p, sizeof(s_a.p));
        }
        if (why && bad++ < 12) {
            char dis[64];
            dsp56k_disassemble_words(w, s_a.p[(uint16_t)(s_a.d.pc)], 0, dis, sizeof(dis));
            printf("  FAILED: seed %llu: %06X %-36s %s (pc %04X/%04X clk %llu/%llu)\n", (unsigned long long)seed, w,
                   dis, why, s_a.d.pc, s_b.d.pc, (unsigned long long)s_a.d.clk, (unsigned long long)s_b.d.clk);
        }
    }
#ifdef DSP56K_JIT
    dsp56k_jit_stats_t st;
    dsp56k_jit_stats(&s_b.d, &st);
    printf("insncheck: the translator's blocks ran %llu words (%llu of them by the core's code), %ld words it "
           "made no block for\n", (unsigned long long)st.insns, (unsigned long long)st.helped, helped);
#endif
    printf("insncheck: %ld words, %ld differ\n", n, bad);
    return bad ? 1 : 0;
}

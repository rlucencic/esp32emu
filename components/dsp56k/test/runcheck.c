/*
 * runcheck: dsp56k_run() against dsp56k_step() on a reference core
 * (dsp56k.h's `reference`: execute() for every word). The run takes a short
 * way while nothing can make an interrupt due (`attn`), its words (and the
 * step's) by their decoded forms. Random programs (random words at P:$0100,
 * random fast and long interrupt vectors, random registers, IPR, SR, the
 * SSI and the SCI timer on, wait states) run both ways with the same
 * outside events at the same clocks (SSI words, IRQA/IRQB edges, NMI, host
 * writes and reads, the machine's idle wait at a loop head or the PC): every register, the stack, the peripherals' state and
 * all memory must come out the same.
 *
 *   runcheck [programs [seed]]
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

enum { EV_SLOT, EV_IRQA, EV_IRQB, EV_NMI, EV_HOST_W, EV_HOST_R, EV_IDLE };
typedef struct {
    uint64_t t;
    int kind;
    uint32_t a, b;
} ev_t;

#define MAX_EV 4096
static ev_t s_ev[MAX_EV];
static int s_nev;

static int ev_cmp(const void *x, const void *y)
{
    const ev_t *a = x, *b = y;
    return a->t < b->t ? -1 : a->t > b->t ? 1 : 0;
}

static void setup(inst_t *s, uint64_t seed)
{
    s_rng = seed * 0x9E3779B97F4A7C15ull | 1;
    for (int i = 0; i < 8; i++) {
        rnd();
    }
    memset(s->x, 0, sizeof(s->x));
    memset(s->y, 0, sizeof(s->y));
    memset(s->p, 0, sizeof(s->p));
    dsp56k_t *d = &s->d;
    dsp56k_init(d, NULL);
    dsp56k_map(d, DSP56K_X, 0, 65536, s->x);
    dsp56k_map(d, DSP56K_Y, 0, 65536, s->y);
    dsp56k_map(d, DSP56K_P, 0, 65536, s->p);
    dsp56k_set_reset(d, false, 0);
    for (int i = 0; i < 65536; i++) {
        s->x[i] = rnd() & 0xFFFFFF;
        s->y[i] = rnd() & 0xFFFFFF;
    }
    for (int i = 0; i < 256; i++) {
        dsp56k_poke(d, DSP56K_X, (uint16_t)i, rnd() & 0xFFFFFF);
        dsp56k_poke(d, DSP56K_Y, (uint16_t)i, rnd() & 0xFFFFFF);
    }
    /* the vectors: a fast interrupt (two random words, or NOPs), or a long one
       (JSR to a handler: random words, RTI) */
    for (int v = 0; v < 32; v++) {
        uint16_t at = (uint16_t)(v * 2);
        unsigned k = rnd() % 4;
        if (k == 0) {
            uint16_t h = (uint16_t)(0x1C0 + (v % 4) * 16);
            dsp56k_poke(d, DSP56K_P, at, 0x0D0000 | h);     /* JSR h */
            dsp56k_poke(d, DSP56K_P, (uint16_t)(at + 1), 0);
            for (int i = 0; i < 6; i++) {
                dsp56k_poke(d, DSP56K_P, (uint16_t)(h + i), rnd() % 3 ? rnd() & 0xFFFFFF : 0);
            }
            dsp56k_poke(d, DSP56K_P, (uint16_t)(h + 6), 0x000004);  /* RTI */
        } else if (k == 1) {
            dsp56k_poke(d, DSP56K_P, at, 0);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(at + 1), 0);
        } else {
            dsp56k_poke(d, DSP56K_P, at, rnd() & 0xFFFFFF);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(at + 1), rnd() % 2 ? rnd() & 0xFFFFFF : 0);
        }
    }
    /* the program: random words, some of them a word repeated (loops), then back */
    for (int i = 0x100; i < 0x180; i++) {
        uint32_t w = rnd() & 0xFFFFFF;
        switch (rnd() % 16) {
        case 0: w = 0x0C0000 | (0x100 + rnd() % 0x80); break;                       /* JMP back */
        case 1: w = 0x0600A0 | (rnd() % 8) << 8; break;                             /* REP #n */
        case 2: w = 0x060080 | (2 + rnd() % 4) << 8; break;                         /* DO #n,la */
        case 3: w = 0x0000B8 | (rnd() & 0xFF) << 8 | (rnd() % 2) << 6; break;       /* ANDI/ORI #,MR */
        case 4: w = 0x08F4BF; break;                                                /* MOVEP #,X:$FFFF */
        default: break;
        }
        dsp56k_poke(d, DSP56K_P, (uint16_t)i, w);
        if ((w & 0xFF00FF) == 0x060080) {                   /* DO: its LA a little further */
            i++;
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, (uint32_t)(i + 1) + rnd() % 4);
        } else if (w == 0x08F4BF) {
            i++;
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, rnd() & 0xFFFF);
        }
    }
    dsp56k_poke(d, DSP56K_P, 0x180, 0x0C0100);              /* JMP $0100 */
    d->pc = 0x100;
    /* registers */
    dsp56k_set_acc(d, 0, ((int64_t)rnd() << 32 | rnd()) >> 8);
    dsp56k_set_acc(d, 1, ((int64_t)rnd() << 32 | rnd()) >> 8);
    d->x0 = (int32_t)(rnd() << 8) >> 8;
    d->x1 = (int32_t)(rnd() << 8) >> 8;
    d->y0 = (int32_t)(rnd() << 8) >> 8;
    d->y1 = (int32_t)(rnd() << 8) >> 8;
    for (int i = 0; i < 8; i++) {
        d->r[i] = (uint16_t)rnd();
        d->n[i] = (uint16_t)(rnd() % 4 ? rnd() % 8 : rnd());
        d->m[i] = rnd() % 4 ? 0xFFFF : (uint16_t)(rnd() % 64);
    }
    d->sr = (uint16_t)((rnd() % 4) << 8);                   /* the mask */
    d->ipr = (uint16_t)rnd();
    /* the SSI: on, its interrupts as chosen; the SCI timer sometimes */
    d->pcc = 0x1F8 | (rnd() % 2 ? 7 : 0);
    d->ssi.crb = (uint16_t)(0x1000 | 0x2000 | (rnd() % 4) << 14);
    if (d->pcc & 7 && rnd() % 2) {
        d->sci.scr = 0x2000;
        d->sci.sccr = (uint16_t)(2 + rnd() % 16);
        d->next_timer = d->clk + 64u * (d->sci.sccr + 1);
    }
    d->pbc = rnd() % 2;
    d->hi.hcr = (uint8_t)(rnd() % 8);
    if (rnd() % 3 == 0) {
        dsp56k_set_bcr(d, (uint16_t)rnd());
    }
}

static void events(uint64_t end)
{
    s_nev = 0;
    uint64_t t = 0;
    while (s_nev < MAX_EV - 8) {
        t += 150 + rnd() % 120;
        if (t >= end) {
            break;
        }
        s_ev[s_nev++] = (ev_t){ t, EV_SLOT, rnd() & 0xFFFFFF, rnd() % 4 == 0 };
        switch (rnd() % 24) {
        case 0: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IRQA, rnd() % 2, 0 }; break;
        case 1: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IRQB, rnd() % 2, 0 }; break;
        case 2: if (rnd() % 8 == 0) s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_NMI, 0, 0 }; break;
        case 3: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_HOST_W, rnd() % 8, rnd() & 0xFF }; break;
        case 4: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_HOST_R, rnd() % 8, 0 }; break;
        case 5: case 6: case 7:                         /* the machine's idle wait: a loop head or where it is */
            s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IDLE, rnd() % 2 ? 0x100 + rnd() % 0x80 : 0x10000,
                                    rnd() % 3000 };
            break;
        default: break;
        }
    }
    qsort(s_ev, (size_t)s_nev, sizeof(s_ev[0]), ev_cmp);
}

static void apply(dsp56k_t *d, const ev_t *e)
{
    unsigned f;
    switch (e->kind) {
    case EV_SLOT: dsp56k_ssi_slot(d, e->a, DSP56K_SSI_RX_VALID | (e->b ? DSP56K_SSI_FIRST : 0), &f); break;
    case EV_IRQA: dsp56k_set_irqa(d, e->a != 0); break;
    case EV_IRQB: dsp56k_set_irqb(d, e->a != 0); break;
    case EV_NMI: dsp56k_nmi(d); break;
    case EV_HOST_W: dsp56k_host_write(d, (int)e->a, (uint8_t)e->b); break;
    case EV_IDLE: dsp56k_idle_until(d, e->a > 0xFFFF ? d->pc : (uint16_t)e->a, d->clk + e->b); break;
    default: dsp56k_host_read(d, (int)e->a); break;
    }
}

/* By steps (each the whole way) or by runs, to the same event times */
static void go(dsp56k_t *d, uint64_t end, int by_steps)
{
    int i = 0;
    while (d->clk < end) {
        while (i < s_nev && s_ev[i].t <= d->clk) {
            apply(d, &s_ev[i++]);
        }
        d->until = i < s_nev && s_ev[i].t < end ? s_ev[i].t : end;
        if (by_steps) {
            while (d->clk < d->until) {
                dsp56k_step(d);
            }
        } else {
            dsp56k_run(d);
        }
    }
}

/* Everything but the page pointers and the attention flag */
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
    a.reference = b.reference = false;                  /* (the reference's own flag) */
    a.ops = b.ops = NULL;                               /* (the decoded words: each run's own) */
    a.ops_mask = b.ops_mask = 0;
    memset(a.ops_own, 0, sizeof(a.ops_own));
    memset(b.ops_own, 0, sizeof(b.ops_own));
    memset(a.vec_w, 0, sizeof(a.vec_w));                /* (the vector words' lengths: a cache too) */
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
        snprintf(why, sizeof(why), "state at byte %zu (pc %04X/%04X clk %llu/%llu insns %u/%u)", k, a.pc, b.pc,
                 (unsigned long long)a.clk, (unsigned long long)b.clk, a.insns, b.insns);
        return why;
    }
    if (memcmp(s_a.x, s_b.x, sizeof(s_a.x))) return "X memory";
    if (memcmp(s_a.y, s_b.y, sizeof(s_a.y))) return "Y memory";
    if (memcmp(s_a.p, s_b.p, sizeof(s_a.p))) return "P memory";
    return NULL;
}

/* RUNCHECK_DEBUG=seed: the smallest end at which the two ways differ, and the
 * last instructions before it (by steps) */
static void debug(uint64_t seed)
{
    uint64_t full = 20000 + (seed % 5) * 20000, lo = 0, hi = full;
    while (hi - lo > 1) {
        uint64_t mid = (lo + hi) / 2;
        setup(&s_a, seed);
        s_a.d.reference = true;
        events(full);
        setup(&s_b, seed);
        go(&s_a.d, mid, 1);
        go(&s_b.d, mid, 0);
        if (differs()) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    printf("differs from end %llu\n", (unsigned long long)hi);
    {   /* the run's last calls */
        setup(&s_b, seed);
        events(full);
        dsp56k_t *r = &s_b.d;
        int i = 0;
        while (r->clk < hi) {
            while (i < s_nev && s_ev[i].t <= r->clk) {
                if (r->clk + 400 > hi) printf("  run event %d (%u %u) at %llu\n", s_ev[i].kind, s_ev[i].a, s_ev[i].b, (unsigned long long)r->clk);
                apply(r, &s_ev[i++]);
            }
            r->until = i < s_nev && s_ev[i].t < hi ? s_ev[i].t : hi;
            uint64_t c0 = r->clk; uint16_t p0 = r->pc;
            dsp56k_run(r);
            if (r->clk + 400 > hi) printf("  run %llu..%llu (until %llu): pc %04X -> %04X vec %d idle %llu@%04X\n", (unsigned long long)c0, (unsigned long long)r->clk, (unsigned long long)r->until, p0, r->pc, r->in_vector, (unsigned long long)r->idle_clk, r->idle_pc);
        }
    }
    setup(&s_b, seed);
    events(full);
    go(&s_b.d, hi, 0);
    setup(&s_a, seed);
    s_a.d.reference = true;
    go(&s_a.d, lo > 300 ? lo - 300 : 0, 1);
    dsp56k_t *d = &s_a.d;
    int i = 0;
    while (i < s_nev && s_ev[i].t <= d->clk) {
        i++;
    }
    while (d->clk < hi) {
        while (i < s_nev && s_ev[i].t <= d->clk) {
            printf("  event %d (%u %u) at %llu\n", s_ev[i].kind, s_ev[i].a, s_ev[i].b, (unsigned long long)d->clk);
            apply(d, &s_ev[i++]);
        }
        d->until = i < s_nev && s_ev[i].t < hi ? s_ev[i].t : hi;
        char dis[64];
        dsp56k_disassemble(d, d->pc, dis, sizeof(dis));
        printf("  %6llu %04X %-36s SR %04X SP %02X LA %04X LC %04X vec %d rep %u pend %05X\n",
               (unsigned long long)d->clk, d->pc, dis, d->sr, d->sp, d->la, d->lc, d->in_vector, d->rep_count,
               d->pending);
        dsp56k_step(d);
    }
    printf("step: pc %04X clk %llu SR %04X SP %02X LA %04X LC %04X A %014llX B %014llX\n", s_a.d.pc,
           (unsigned long long)s_a.d.clk, s_a.d.sr, s_a.d.sp, s_a.d.la, s_a.d.lc,
           (unsigned long long)dsp56k_acc(&s_a.d, 0) & 0xFFFFFFFFFFFFFFull,
           (unsigned long long)dsp56k_acc(&s_a.d, 1) & 0xFFFFFFFFFFFFFFull);
    printf("run:  pc %04X clk %llu SR %04X SP %02X LA %04X LC %04X A %014llX B %014llX\n", s_b.d.pc,
           (unsigned long long)s_b.d.clk, s_b.d.sr, s_b.d.sp, s_b.d.la, s_b.d.lc,
           (unsigned long long)dsp56k_acc(&s_b.d, 0) & 0xFFFFFFFFFFFFFFull,
           (unsigned long long)dsp56k_acc(&s_b.d, 1) & 0xFFFFFFFFFFFFFFull);
}

int main(int argc, char **argv)
{
    if (getenv("RUNCHECK_DEBUG")) {
        debug(strtoull(getenv("RUNCHECK_DEBUG"), NULL, 0));
        return 0;
    }
    int n = argc > 1 ? atoi(argv[1]) : 300;
    int self = getenv("RUNCHECK_SELF") != NULL;         /* (the harness itself: steps both ways) */
    uint64_t seed0 = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    int bad = 0;
    uint64_t insns = 0, ints = 0;
    for (int k = 0; k < n; k++) {
        uint64_t seed = seed0 + (uint64_t)k;
        uint64_t end = 20000 + (seed % 5) * 20000;
        setup(&s_a, seed);
        s_a.d.reference = !self;                        /* (execute() and the requests in full: the reference) */
        events(end);
        setup(&s_b, seed);
        if (seed & 1) {
            static uint32_t ops[DSP56K_OPS_FULL];
            dsp56k_set_ops(&s_b.d, ops);                /* (half the runs with a machine's full table) */
        }
        go(&s_a.d, end, 1);
        go(&s_b.d, end, self);
        const char *why = differs();
        insns += s_a.d.insns;
        ints += s_a.d.illegal_seen;
        if (why) {
            if (bad++ < 10) {
                printf("  FAILED: seed %llu: %s\n", (unsigned long long)seed, why);
            }
        }
    }
    printf("runcheck: %d programs (%llu instructions), %d differ\n", n, (unsigned long long)insns, bad);
    return bad ? 1 : 0;
}

/*
 * The DSP56001 core's benchmark (dsp56k_bench.h)
 */
#include <string.h>
#include "dsp56k_bench.h"

#define BENCH_HZ    20000000u
#define BENCH_WORDS 96000u                              /* SSI words a second: 48 kHz stereo */

static void map_sram(dsp56k_t *d, uint32_t *sram)
{
    for (uint32_t a = 0; a < 0x10000; a += 0x4000) {    /* (as the Indigo: X: and P: with A14 inverted) */
        dsp56k_map(d, DSP56K_X, a, 0x4000, sram + ((a ^ 0x4000) & 0x7FFF));
        dsp56k_map(d, DSP56K_P, a, 0x4000, sram + ((a ^ 0x4000) & 0x7FFF));
        dsp56k_map(d, DSP56K_Y, a, 0x4000, sram + (a & 0x7FFF));
    }
    dsp56k_map(d, DSP56K_Y, 0xFF00, 256, NULL);
}

static void idle_setup(dsp56k_t *d)
{
    static const uint32_t vectors[8] = { 0x085FAF, 0x000000, 0x085FAF, 0x000000,   /* SSI receive (and exception) */
                                         0x08E3EF, 0x7B5B00, 0x08E3EF, 0x7B5B00 };  /* SSI transmit */
    for (int i = 0; i < 8; i++) {
        dsp56k_poke(d, DSP56K_P, (uint16_t)(0x0C + i), vectors[i]);
    }
    dsp56k_poke(d, DSP56K_P, 0xE000, 0x000000);         /* the main loop: NOP / JMP $E000, waiting */
    dsp56k_poke(d, DSP56K_P, 0xE001, 0x0AF080);
    dsp56k_poke(d, DSP56K_P, 0xE002, 0x00E000);
    d->pc = 0xE000;
    d->r[3] = 0x0071;
    d->n[3] = 0;
    d->m[3] = 0x00BF;
    d->r[7] = 0x0070;
    d->m[7] = 0x00BF;
    d->sr = 0x0010;                                     /* (hdsp.lod's: mask 0) */
    d->ipr = 0xB009;
    d->ssi.cra = 0x6000;
    d->ssi.crb = 0xF100;
    d->pcc = 0x1F8;
    dsp56k_set_bcr(d, 0x0004);
    dsp56k_idle_until(d, 0xE000, UINT64_MAX);
}

/* Like the PROM's chime (its oscillators, ours not its code): four wavetable
 * voices from the sine ROM (linear interpolation, an amplitude each), a
 * sample a word, the TDE poll between; a56 from:
 * ; four wavetable voices from the sine ROM, a sample a word
 * 	org	p:$40
 * synth	move	#$100,r0
 * 	move	#$10,r4
 * 	move	#$18,r5
 * 	move	#$20,r6
 * 	clr	b
 * 	move	b,y:$30
 * 	do	#4,vend
 * 	move	l:(r4),a10
 * 	move	l:(r5)+,x
 * 	add	x,a
 * 	move	#>$ff,x0
 * 	and	x0,a
 * 	move	a1,n0
 * 	move	a0,a1
 * 	lsr	a	a10,l:(r4)+
 * 	move	a1,y1
 * 	move	y:(r0+n0),x1
 * 	move	(r0)+
 * 	tfr	x1,a	y:(r0+n0),b
 * 	sub	a,b	(r0)-
 * 	move	b,x0
 * 	macr	x0,y1,a
 * 	move	x:(r6)+,x0	a,y0
 * 	mpyr	y0,x0,a	y:$30,b
 * 	add	a,b
 * 	move	b,y:$30
 * vend
 * 	move	y:$30,a
 * tde	jclr	#6,x:$ffee,tde
 * 	movep	a,x:$ffef
 * 	jmp	synth
 * 	end
 */
static const uint32_t s_synth[] = {
    0x60F400, 0x000100, 0x341000, 0x351800, 0x362000, 0x20001B, 0x5F7000, 0x000030,
    0x060480, 0x00005F, 0x40E400, 0x42DD00, 0x200020, 0x44F400, 0x0000FF, 0x200046,
    0x219800, 0x210C00, 0x405C23, 0x218700, 0x4DE800, 0x205800, 0x5FE861, 0x20501C,
    0x21E400, 0x2000C3, 0x109E00, 0x5FF0D1, 0x000030, 0x200018, 0x5F7000, 0x000030,
    0x5EF000, 0x000030, 0x0AAE86, 0x000062, 0x08CE2F, 0x0AF080, 0x000040
};

static void synth_setup(dsp56k_t *d)
{
    for (unsigned i = 0; i < sizeof(s_synth) / sizeof(s_synth[0]); i++) {
        dsp56k_poke(d, DSP56K_P, (uint16_t)(0x40 + i), s_synth[i]);
    }
    for (int v = 0; v < 4; v++) {
        dsp56k_poke(d, DSP56K_X, (uint16_t)(0x18 + v), (uint32_t)(1 + v));       /* increments: index */
        dsp56k_poke(d, DSP56K_Y, (uint16_t)(0x18 + v), 0x123456u * (uint32_t)(v + 1) & 0xFFFFFF);   /* fraction */
        dsp56k_poke(d, DSP56K_X, (uint16_t)(0x20 + v), 0x200000);                 /* amplitudes: 1/4 */
    }
    d->m[0] = 0x00FF;
    d->pc = 0x40;
    d->omr = 0x06;                                      /* (mode 2, the data ROMs) */
    d->ipr = 0x3000;                                    /* (the SSI's interrupts off: polled) */
    d->ssi.cra = 0x6000;
    d->ssi.crb = 0x3100;
    d->pcc = 0x1F8;
    dsp56k_set_bcr(d, 0x0004);
    dsp56k_map(d, DSP56K_X, 0, 0, NULL);                /* (the pages for the OMR) */
}

void dsp56k_bench(dsp56k_t *d, uint32_t *sram, int which, uint32_t ms, uint32_t *insns, uint32_t *words)
{
    memset(sram, 0, 0x8000 * sizeof(uint32_t));
    dsp56k_init(d, NULL);
    map_sram(d, sram);
    dsp56k_set_reset(d, false, 2);
    if (which == DSP56K_BENCH_SYNTH) {
        synth_setup(d);
    } else {
        idle_setup(d);
    }
    uint64_t step = ((uint64_t)BENCH_HZ << 32) / BENCH_WORDS, next = (d->clk << 32) + step, target = d->clk;
    uint32_t n = 0, i0 = d->insns;
    for (uint32_t t = 0; t < ms; t++) {
        target += BENCH_HZ / 1000;
        while (d->clk < target) {                       /* (as esp32sgi's ip12.c: to each SSI word) */
            uint64_t slot = next >> 32;
            d->until = slot < target ? slot : target;
            dsp56k_run(d);
            while (d->clk >= next >> 32) {
                unsigned f;
                dsp56k_ssi_slot(d, 0, DSP56K_SSI_RX_VALID | (n & 1 ? 0 : DSP56K_SSI_FIRST), &f);
                n++;
                next += step;
            }
        }
    }
    *insns = d->insns - i0;
    *words = n;
}

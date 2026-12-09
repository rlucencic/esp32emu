#pragma once
/*
 * A benchmark of the DSP56001 core (dsp56k_bench.c) on the two loads the SGI
 * Indigo gives it, without the machine around it: what each costs the host.
 *
 *   DSP56K_BENCH_IDLE   IRIX's idle: hdsp.lod's SSI handlers (receive:
 *                       MOVEP X:$FFEF,X:(R7)+ / NOP; transmit: MOVEP
 *                       Y:(R3),X:$FFEF / MOVE N3,Y:(R3)+), a word every
 *                       208 clocks (48 kHz stereo), the main loop waiting
 *                       (dsp56k_idle_until()); its IPR, SSI and BCR
 *   DSP56K_BENCH_SYNTH  work like the PROM's start-up chime's (not its code):
 *                       four wavetable voices from the sine ROM, a sample a
 *                       word, the TDE poll between
 *
 * d: the caller's (dsp56k_init()'d here); sram: 32K words of the caller's,
 * mapped as the Indigo maps its SRAM. Runs ms of DSP time (20 MHz) through
 * dsp56k_run() in the slices a machine would (to each SSI word); the
 * instructions and SSI words in *insns and *words.
 */
#include "dsp56k.h"

enum { DSP56K_BENCH_IDLE, DSP56K_BENCH_SYNTH };

void dsp56k_bench(dsp56k_t *d, uint32_t *sram, int which, uint32_t ms, uint32_t *insns, uint32_t *words);

/* The translator for the next benchmarks (dsp56k_jit_init()'s state and
 * code; NULL: none, as before) */
void dsp56k_bench_jit(void *state, void *code, uint32_t code_bytes);

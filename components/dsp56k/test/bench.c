/* bench [ms]: dsp56k_bench.h's two loads on the host: ns a DSP instruction and an SSI word */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "dsp56k_bench.h"

static dsp56k_t s_d;
static uint32_t s_sram[0x8000];

int main(int argc, char **argv)
{
    uint32_t ms = argc > 1 ? (uint32_t)atoi(argv[1]) : 2000;
    static const char *const names[] = { "idle (hdsp.lod's SSI handlers)", "synth (like the chime)" };
    for (int which = 0; which < 2; which++) {
        uint32_t insns, words;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        dsp56k_bench(&s_d, s_sram, which, ms, &insns, &words);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ns = (double)(t1.tv_sec - t0.tv_sec) * 1e9 + (double)(t1.tv_nsec - t0.tv_nsec);
        printf("%-32s %u ms: %.1f M instructions a second of DSP time, %.1f ns an instruction, %.0f ns an SSI "
               "word, %.1f%% of real time\n", names[which], ms, insns / (ms / 1000.0) / 1e6, ns / insns, ns / words,
               ns / ((double)ms * 1e6) * 100.0);
    }
    return 0;
}

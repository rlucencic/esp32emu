/*
 * Between x86.c and x386.c (the 386's engine): x86.c's public functions
 * hand a 386 over to these.
 */
#pragma once

#include "x86.h"

#if X86_HAS_386
int32_t x386_run(x86_t *c, int32_t clocks);
int32_t x386_step(x86_t *c);
void x386_reset(x86_t *c);
void x386_load_seg(x86_t *c, int s, uint16_t sel);
void x386_interrupt(x86_t *c, uint8_t n);
void x386_flush(x86_t *c);
uint32_t x386_get_eflags(const x86_t *c);
void x386_set_eflags(x86_t *c, uint32_t f);
#endif

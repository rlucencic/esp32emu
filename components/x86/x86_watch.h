/* Record completed guest data operands in the debugger's linear address space.
 * Instruction fetch, page table walks and debugger peeks bypass these helpers. */
#pragma once
#include "x86.h"
#include "emudbg.h"

#if EMUDBG_ENABLED
/* Keep the range and wrap checks out of the many inlined 286 operands in IRAM. */
static __attribute__((noinline)) void x86_watch_check(x86_t *c, int seg, uint32_t off,
                                                       unsigned size, bool write, const uint8_t *map)
{
    uint32_t base = c->seg[seg].base;
    uint32_t addr = (base + off) & c->addr_mask;
    /* An 8086 word at FFFF wraps within the segment. */
    if (size == 2 && off == 0xffff && c->model < X86_80286) {
        emudbg_watch_access(c->dbg, addr, 1, write);
        emudbg_watch_access(c->dbg, base & c->addr_mask, 1, write);
    } else if (((base + off + size - 1) & c->addr_mask) != addr + size - 1) {
        /* The bus address can wrap at the end of RAM or with A20 masked. */
        for (unsigned i = 0; i < size; i++) {
            emudbg_watch_access(c->dbg, (base + off + i) & c->addr_mask, 1, write);
        }
    } else if (emudbg_map24(map, addr) || emudbg_map24(map, addr + size - 1)) {
        emudbg_watch_access(c->dbg, addr, size, write);
    }
}
#endif

static inline void x86_watch(x86_t *c, int seg, uint32_t off, unsigned size, bool write)
{
#if EMUDBG_ENABLED
    const uint8_t *map = write ? c->watch_write : c->watch_read;
    if (__builtin_expect(map != NULL, 0)) {
        x86_watch_check(c, seg, off, size, write, map);
    }
#endif
}

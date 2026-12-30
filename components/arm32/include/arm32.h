/*
 * ARMv3 CPU core (ARM610 / ARM710) with CP15 2-level MMU, supporting both
 * 26-bit (Prog26/Data26) and 32-bit (Prog32/Data32) execution modes for
 * Acorn RiscPC (RISC OS 3.50 / 3.60 / 3.70).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* CPU IDs (CP15 R0) */
#define ARM32_ID_ARM610     0x41560610u
#define ARM32_ID_ARM710     0x41007100u

/* CPSR bits */
#define ARM32_N             0x80000000u
#define ARM32_Z             0x40000000u
#define ARM32_C             0x20000000u
#define ARM32_V             0x10000000u
#define ARM32_FLAGS         0xF0000000u
#define ARM32_I             0x00000080u
#define ARM32_F             0x00000040u
#define ARM32_MODE_MASK     0x0000001Fu

/* Processor modes (bits 4:0 of CPSR; bit 4 = 1 for 32-bit modes) */
enum {
    ARM32_MODE_USR26 = 0x00,
    ARM32_MODE_FIQ26 = 0x01,
    ARM32_MODE_IRQ26 = 0x02,
    ARM32_MODE_SVC26 = 0x03,
    ARM32_MODE_USR32 = 0x10,
    ARM32_MODE_FIQ32 = 0x11,
    ARM32_MODE_IRQ32 = 0x12,
    ARM32_MODE_SVC32 = 0x13,
    ARM32_MODE_ABT32 = 0x17,
    ARM32_MODE_UND32 = 0x1B,
};

/* CP15 R1 Control Register bits */
#define ARM32_CP15_M        0x0001u     /* MMU enable */
#define ARM32_CP15_A        0x0002u     /* Alignment fault enable */
#define ARM32_CP15_C        0x0004u     /* Cache enable */
#define ARM32_CP15_W        0x0008u     /* Write buffer enable */
#define ARM32_CP15_P        0x0010u     /* Prog32 */
#define ARM32_CP15_D        0x0020u     /* Data32 */
#define ARM32_CP15_L        0x0040u     /* Late abort timing */
#define ARM32_CP15_B        0x0080u     /* Big-endian */
#define ARM32_CP15_S        0x0100u     /* System protection */
#define ARM32_CP15_R        0x0200u     /* ROM protection */

/* Exception vectors */
enum {
    ARM32_VEC_RESET     = 0x00,
    ARM32_VEC_UND       = 0x04,
    ARM32_VEC_SWI       = 0x08,
    ARM32_VEC_PABT      = 0x0C,
    ARM32_VEC_DABT      = 0x10,
    ARM32_VEC_ADDR      = 0x14,
    ARM32_VEC_IRQ       = 0x18,
    ARM32_VEC_FIQ       = 0x1C,
};

#define ARM32_TLB_SIZE      256
#define ARM32_TLB_MASK      (ARM32_TLB_SIZE - 1)

typedef struct {
    uint32_t tag;           /* VA[31:12] | (user << 0) */
    uint32_t gen;
    uint32_t pa_base;       /* PA[31:12] */
    uint8_t *host;          /* direct host page pointer if RAM/ROM, else NULL */
    uint8_t perm;           /* bit 0 = readable, bit 1 = writable */
} arm32_tlb_t;

typedef struct arm32 arm32_t;

typedef struct {
    /* Physical bus access (32-bit physical addresses) */
    uint32_t (*read32)(void *ctx, uint32_t pa);
    uint8_t  (*read8)(void *ctx, uint32_t pa);
    void     (*write32)(void *ctx, uint32_t pa, uint32_t val);
    void     (*write8)(void *ctx, uint32_t pa, uint8_t val);
    /* Optional fast host pointer for a 4 KB physical page (NULL for I/O) */
    uint8_t *(*fast_page)(void *ctx, uint32_t pa, bool write);
    /* Optional external coprocessor handler (other than CP15) */
    bool     (*coprocessor)(void *ctx, arm32_t *cpu, uint32_t insn);
    void *ctx;
} arm32_bus_t;

struct arm32 {
    uint32_t r[16];         /* active registers; r[15] is next instruction PC */
    uint32_t cpsr;
    uint32_t spsr;          /* active SPSR (for non-user modes) */

    /* Banked registers */
    uint32_t usr_r[7];      /* R8..R14 */
    uint32_t fiq_r[7];      /* R8..R14 */
    uint32_t irq_r[2];      /* R13..R14 */
    uint32_t svc_r[2];      /* R13..R14 */
    uint32_t abt_r[2];      /* R13..R14 */
    uint32_t und_r[2];      /* R13..R14 */
    uint32_t spsr_bank[5];  /* 0=FIQ, 1=IRQ, 2=SVC, 3=ABT, 4=UND */

    /* CP15 System Control & MMU */
    uint32_t cpu_id;
    uint32_t cp15_ctrl;
    uint32_t cp15_ttb;
    uint32_t cp15_dacr;
    uint32_t cp15_fsr;
    uint32_t cp15_far;

    /* Software TLB */
    arm32_tlb_t tlb[ARM32_TLB_SIZE];
    uint32_t tlb_gen;

    /* Interrupt lines */
    bool irq_line;
    bool fiq_line;

    /* Execution budget & cycle counter */
    int32_t left;
    uint64_t ticks;
    arm32_bus_t bus;
};

void arm32_init(arm32_t *cpu, uint32_t cpu_id, const arm32_bus_t *bus);
void arm32_reset(arm32_t *cpu);
void arm32_set_irq(arm32_t *cpu, bool on);
void arm32_set_fiq(arm32_t *cpu, bool on);
void arm32_tlb_flush(arm32_t *cpu);
int  arm32_run(arm32_t *cpu, int cycles);

/* Side-effect-free virtual-to-physical translation (for debugger/peek) */
bool arm32_translate(arm32_t *cpu, uint32_t va, bool write, bool user, uint32_t *pa_out);

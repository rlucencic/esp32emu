/*
 * Motorola DSP56001 core (the DSP56000 family's 24-bit DSP), for the SGI
 * IRIS Indigo R3000's audio processor (../esp32sgi: IRIX's audio runs on
 * the IP12's DSP56001, 20 MHz) and a future Atari Falcon030 (its DSP56001
 * at 32 MHz).
 *
 * PROPOSED API ONLY (2026-12-07): no implementation exists yet. The design,
 * with every fact's source in Motorola's manuals, is
 * docs/dsp56001-sketch-2026-12-07.md ("the sketch" below, its section
 * numbers in brackets).
 *
 * Instruction level: the 56001's instruction set (not the DSP56002's INC,
 * DEC, DEBUG, DEBUGcc, MPY/MAC #n: those are illegal here), each
 * instruction's documented cycles (the DSP56K Family Manual's tables A-6 to
 * A-14) with the bus control register's wait states, the data ALU exact to
 * the bit (fractional multiply, 56-bit accumulate, convergent rounding,
 * scaling, limiting, the CCR) [3], the AGU's linear, modulo and
 * reverse-carry arithmetic, the 15-level system stack, DO and REP loops,
 * the pipeline effects programs can see (an AGU register written by a move
 * is used one instruction later, a change of OMR's map one instruction
 * later) [5], fast and long interrupts with their priorities [6].
 *
 * Time is counted in oscillator clocks (an instruction cycle is 2), since
 * power-on: `clk`. dsp56k_run() runs instructions until `until`.
 *
 * Memory: the internal RAMs and ROMs (P: 512 words, X: and Y: 256 words
 * each, the X and Y data ROMs at $100-$1FF when OMR's DE is set, the 32-word
 * bootstrap ROM in mode 1) and the on-chip peripherals (X:$FFC0-$FFFF) are
 * the core's own. External memory goes through a table of 256-word pages
 * per space (a host pointer to 256 words, 24 bits used in each uint32_t),
 * NULL to the bus callbacks: I/O (Y:$FFC0-$FFFF on both machines' DSPs) and
 * anything else the machine handles itself. Pages may alias each other (the
 * Indigo's one SRAM is X:, Y: and P: at once): the core checks the words it
 * decoded before it reuses them, so a write through any page, a host CPU's
 * write or a DMA into the memory is seen without telling the core [9.3].
 *
 * Peripherals [7]: the host interface (both sides: the DSP's HCR/HSR/HRX/
 * HTX, the host's eight byte registers, host commands, the HREQ pin; its
 * DMA modes by the HACK strobe), the SSI at the word level (the machine
 * delivers frames or time slots with external clocks; with an internal clock
 * the core times them and calls the bus), the SCI (its timer interrupt;
 * bytes in and out), ports B and C as general-purpose pins, the IPR and BCR.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define DSP56K_HOT  IRAM_ATTR
#else
#define DSP56K_HOT
#endif

/* Memory spaces */
enum { DSP56K_X, DSP56K_Y, DSP56K_P };

#define DSP56K_PAGE_SHIFT   8
#define DSP56K_PAGE_WORDS   (1u << DSP56K_PAGE_SHIFT)       /* 256 */
#define DSP56K_PAGES        (65536u >> DSP56K_PAGE_SHIFT)   /* 256 per space */
#define DSP56K_WORD_MASK    0x00FFFFFFu

/* SR: MR (high byte) and CCR (low byte). The 56001 has no S (bit 7) and no
 * DM (bit 14): the DSP56002's. Bits 7, 12, 14 read 0 [UM 6.4.2].
 */
enum {
    DSP56K_C = 0x0001, DSP56K_V = 0x0002, DSP56K_Z = 0x0004, DSP56K_N = 0x0008,
    DSP56K_U = 0x0010, DSP56K_E = 0x0020, DSP56K_L = 0x0040,
    DSP56K_I0 = 0x0100, DSP56K_I1 = 0x0200,         /* interrupt mask */
    DSP56K_S0 = 0x0400, DSP56K_S1 = 0x0800,         /* scaling mode */
    DSP56K_T = 0x2000,                              /* trace */
    DSP56K_LF = 0x8000,                             /* loop flag */
};

/* OMR (only these bits; the 56001 has no stack extension bit) [UM 6.4.3] */
enum {
    DSP56K_MA = 0x01, DSP56K_MB = 0x02,             /* operating mode 0-3 */
    DSP56K_DE = 0x04,                               /* data ROMs enabled */
    DSP56K_SD = 0x40,                               /* STOP delay */
    DSP56K_EA = 0x80,                               /* BS/WT instead of BR/BG */
};

/* SP: the stack pointer (bits 3-0), stack error (4), underflow (5) */
enum { DSP56K_SP_SE = 0x10, DSP56K_SP_UF = 0x20 };

/* Exception vectors (P: addresses, two words each) [UM Table 8-2] */
enum {
    DSP56K_VEC_RESET = 0x00, DSP56K_VEC_STACK = 0x02, DSP56K_VEC_TRACE = 0x04,
    DSP56K_VEC_SWI = 0x06, DSP56K_VEC_IRQA = 0x08, DSP56K_VEC_IRQB = 0x0A,
    DSP56K_VEC_SSI_RX = 0x0C, DSP56K_VEC_SSI_RX_EXC = 0x0E,
    DSP56K_VEC_SSI_TX = 0x10, DSP56K_VEC_SSI_TX_EXC = 0x12,
    DSP56K_VEC_SCI_RX = 0x14, DSP56K_VEC_SCI_RX_EXC = 0x16,
    DSP56K_VEC_SCI_TX = 0x18, DSP56K_VEC_SCI_IDLE = 0x1A, DSP56K_VEC_SCI_TIMER = 0x1C,
    DSP56K_VEC_NMI = 0x1E, DSP56K_VEC_HOST_RX = 0x20, DSP56K_VEC_HOST_TX = 0x22,
    DSP56K_VEC_HOST_CMD = 0x24,                     /* the default (HV = $12): 2 x HV */
    DSP56K_VEC_ILLEGAL = 0x3E,
};

/* Host interface registers as the host sees them (HA2-HA0) [UM 10.2.3] */
enum {
    DSP56K_HOST_ICR = 0, DSP56K_HOST_CVR = 1, DSP56K_HOST_ISR = 2, DSP56K_HOST_IVR = 3,
    DSP56K_HOST_UNUSED = 4,                         /* reads $00 */
    DSP56K_HOST_RXH = 5, DSP56K_HOST_RXM = 6, DSP56K_HOST_RXL = 7,   /* TXH/TXM/TXL when written */
};

/* An SSI time slot (frame, in normal mode) given to or by the machine */
enum {
    DSP56K_SSI_RX_VALID = 0x01,                     /* a word was received in this slot */
    DSP56K_SSI_FIRST = 0x02,                        /* the frame's first slot (TFS/RFS) */
    DSP56K_SSI_TX_VALID = 0x10,                     /* returned: STD drove a word (else high-Z: TSR) */
    DSP56K_SSI_TX_UNDERRUN = 0x20,                  /* returned: TUE, the last word sent again */
};

typedef struct dsp56k dsp56k_t;

typedef struct {
    /* External memory the page table leaves NULL (24-bit words; addr is the
     * DSP's 16-bit address in that space). Y:$FFC0-$FFFF on both machines:
     * the Indigo's HPC1.5 DSP registers, the Falcon's (none known yet).
     * The core adds the BCR's wait states; a callback may add more (the WT
     * pin) to `wait`.
     */
    uint32_t (*read)(void *ctx, int space, uint16_t addr);
    void (*write)(void *ctx, int space, uint16_t addr, uint32_t v);

    /* Ports B (0) and C (1) as general-purpose pins: an output changed
     * (the pins' levels as driven, with the direction register), and the
     * input pins' levels when the program reads PBD/PCD. Pins the host
     * interface, SSI or SCI own aren't GPIO and don't appear here.
     */
    void (*port_out)(void *ctx, int port, uint16_t levels, uint16_t ddr);
    uint16_t (*port_in)(void *ctx, int port);

    /* The host interface's HREQ pin changed (asserted: the host should
     * read, write, or in DMA mode strobe HACK) */
    void (*hreq)(void *ctx, bool asserted);

    /* SSI with an internal clock (CRB's SCKD/SCD2 set): the core reached a
     * time slot; tx is the word STD sends (flags DSP56K_SSI_TX_*), and the
     * callback returns the word received on SRD in the same slot (flags:
     * DSP56K_SSI_RX_VALID if one was). NULL: nothing connected.
     */
    uint32_t (*ssi_slot)(void *ctx, uint32_t tx, unsigned tx_flags, unsigned *rx_flags);
    /* SSI output flags OF0/OF1 (SC0/SC1 as outputs in synchronous mode) */
    void (*ssi_flags)(void *ctx, unsigned of);

    /* SCI: a byte (9 bits with the multidrop/parity bit) sent on TXD */
    void (*sci_tx)(void *ctx, uint16_t data);

    void *ctx;
} dsp56k_bus_t;

/* An accumulator: the 56-bit value in bits 63-8 (A2:A1:A0:00), so A1 is the
 * high word's low 24 bits and A2 its top byte (read sign-extended), A0 the
 * low word's top 24 bits; an overflow out of 56 bits is a 64-bit signed
 * overflow, and "extension in use" a look at the high word only [9.5].
 * Little-endian hosts.
 */
typedef union {
    int64_t v;
    struct { uint32_t lo; int32_t hi; };
} dsp56k_acc_t;

struct dsp56k {
    /* ---- Data ALU ---- */
    dsp56k_acc_t a, b;
    int32_t x0, x1, y0, y1;         /* 24-bit, sign-extended to 32 bits */

    /* ---- AGU ---- */
    uint16_t r[8], n[8], m[8];      /* m: $FFFF linear, $0000 reverse carry, M-1 modulo M */

    /* ---- Program controller ---- */
    uint16_t pc;                    /* the next instruction (between runs, and for the debugger) */
    uint16_t sr;                    /* exact between runs; dsp56k_run() may keep the CCR lazily */
    uint8_t omr;
    uint8_t sp;                     /* SP with SE and UF */
    uint16_t la, lc;
    uint16_t ssh[16], ssl[16];      /* the system stack: locations 1-15 (0 is the overflow slot) */
    uint16_t rep_lc;                /* REP: the LC to restore (the manual's TEMP) */
    uint32_t rep_left;              /* REP: repeats left of the instruction at rep_pc (0: none;
                                       LC = 0 repeats 65,536 times) */
    uint16_t rep_pc;
    uint8_t mode_pins;              /* MODB:MODA, sampled when RESET is released */
    bool in_reset;                  /* RESET held: nothing runs */
    uint8_t wait_state;             /* 0 running, 1 WAIT, 2 STOP */

    /* ---- Interrupts ---- */
    uint32_t pending;               /* sources latched or asserted: bit (vector / 2) */
    uint32_t enabled;               /* sources the IPR and the peripherals' enables allow */
    uint8_t ipl[32];                /* each source's level (3: not maskable), from the IPR */
    bool irqa, irqb;                /* the pins (true: low, asserted) */
    uint8_t fast;                   /* in a fast interrupt's two words: not interruptible */

    /* ---- Time ---- */
    uint64_t clk;                   /* oscillator clocks since power-on */
    uint64_t until;                 /* dsp56k_run() stops before an instruction at or after this */
    uint64_t next_event;            /* the earliest SSI/SCI internal timing event */
    uint32_t wait;                  /* bus callbacks: extra clocks for the access (the WT pin) */
    uint8_t ws[4];                  /* the BCR's wait states: X, Y, P, I/O */
    uint32_t insns;                 /* instructions run (statistics) */

    /* ---- On-chip memory ---- */
    uint32_t pram[512];             /* P:$0000-$01FF (modes 0-2) */
    uint32_t xram[256], yram[256];  /* X:, Y: $0000-$00FF */

    /* ---- External memory: 256-word pages, NULL to the bus ---- */
    uint32_t *page[3][DSP56K_PAGES];
    dsp56k_bus_t bus;

    /* ---- On-chip peripherals (X:$FFC0-$FFFF) ---- */
    uint16_t bcr, ipr;
    uint16_t pbc, pbddr, pbd;       /* port B: host interface or GPIO */
    uint16_t pcc, pcddr, pcd;       /* port C: SCI, SSI or GPIO, pin by pin */
    struct {                        /* host interface [UM 10.2] */
        uint8_t hcr, hsr;           /* DSP side */
        uint8_t icr, cvr, isr, ivr; /* host side */
        uint32_t hrx, htx;          /* the DSP's receive and transmit registers */
        uint8_t rx[3], tx[3];       /* the host's RXH/RXM/RXL, TXH/TXM/TXL */
        uint8_t dma_byte;           /* DMA modes: the byte counter (HA1:HA0) */
        bool hreq;
    } hi;
    struct {                        /* SSI [UM 11.3] */
        uint16_t cra, crb;
        uint8_t sr;                 /* SSISR */
        uint32_t rx, tx;            /* RX and TX registers */
        uint32_t rsr, tsr_word;     /* the shift registers' words */
        bool tx_full, tx_tsr;       /* TX written since the last slot; TSR written (high-Z) */
        uint8_t slot;               /* network mode: the time slot (0 at frame sync) */
        uint64_t next_slot;         /* internal clock: when the next slot ends */
    } ssi;
    struct {                        /* SCI [UM 11.2] */
        uint16_t scr, sccr;
        uint8_t ssr;
        uint32_t srx, stx;
        uint64_t next_timer;        /* the timer interrupt's next tick */
        uint64_t next_bit;          /* the transmitter/receiver's next frame end */
    } sci;

    /* ---- Decoded instructions (opaque to machines) [9.3] ---- */
    void *dcache;                   /* direct-mapped, tagged with the address and the words decoded */
    uint16_t dcache_mask;

    /* The debugger (emudbg.h): before an instruction whose P: address has
     * its bit set in dbg_map, dsp56k_run() calls emudbg_hit() with dbg (NULL:
     * never). Set by emudbg_arch_dsp56k; dsp56k_init() clears them.
     */
    const uint8_t *volatile dbg_map;
    void *dbg;
};

/* Set up: memory unmapped (every page NULL: the bus), the decode cache
 * allocated (internal RAM on the board), held in reset with mode pins 0.
 * dcache_entries: a power of two (0: the default, see the sketch [9.11]).
 */
void dsp56k_init(dsp56k_t *d, const dsp56k_bus_t *bus, unsigned dcache_entries);
void dsp56k_free(dsp56k_t *d);

/* Map `words` words of external memory (a multiple of 256, page aligned)
 * from DSP address `addr` in `space` to host memory (24 bits used per
 * uint32_t), or back to the bus with host NULL. Pages may alias.
 */
void dsp56k_map(dsp56k_t *d, int space, uint32_t addr, uint32_t words, uint32_t *host);

/* The RESET pin. Asserted: the hardware reset's state [UM 8.3] (M registers
 * $FFFF, IPR 0, BCR $FFFF, SP 0, SR $0300, OMR's DE/SD/EA 0, peripherals in
 * reset, their pins general-purpose inputs) and nothing runs. Released: the
 * operating mode from the mode pins (MODB:MODA, 0-3), the first instruction
 * at P:$E000 in mode 2, else P:$0000 (mode 1: the bootstrap ROM's).
 */
void dsp56k_set_reset(dsp56k_t *d, bool asserted, int mode_pins);

/* Run instructions (and interrupts) until d->until; WAIT and STOP spend
 * the time to the next interrupt or `until`. Bus callbacks may lower `until`
 * with dsp56k_end_run().
 */
void dsp56k_run(dsp56k_t *d);

/* One instruction (or an interrupt's two words, or a wait); its clocks */
int dsp56k_step(dsp56k_t *d);

/* From bus callbacks during dsp56k_run(): stop after this instruction */
static inline void dsp56k_end_run(dsp56k_t *d)
{
    d->until = 0;
}

/* The external interrupt pins (asserted = low). IRQA/IRQB are level or
 * falling-edge triggered as the IPR says; called between runs, an edge
 * counts from the last run's `until`.
 */
void dsp56k_set_irqa(dsp56k_t *d, bool asserted);
void dsp56k_set_irqb(dsp56k_t *d, bool asserted);
void dsp56k_nmi(dsp56k_t *d);                   /* the NMI edge (10 V on IRQB on the chip) */

/* The host interface from the host's side (port B as host interface). Call
 * them between runs, with the DSP run up to the host's present (the
 * transfers between the two sides are immediate, see the sketch [7.1]):
 * reg is HA2-HA0 (DSP56K_HOST_*).
 */
uint8_t dsp56k_host_read(dsp56k_t *d, int reg);
void dsp56k_host_write(dsp56k_t *d, int reg, uint8_t v);
/* HACK strobed: in DMA mode the next byte's read (to_host) or write; in
 * interrupt mode the IVR read (a 68000-style vector fetch) */
uint8_t dsp56k_host_ack(dsp56k_t *d, bool to_host, uint8_t v);

/* SSI with external clocks: the machine's frame (normal mode) or time slot
 * (network mode) ends now. rx is the word shifted in on SRD (MSB-aligned to
 * the word length, flags DSP56K_SSI_RX_VALID, DSP56K_SSI_FIRST at frame
 * sync); returns the word STD sent in it, with *tx_flags.
 */
uint32_t dsp56k_ssi_slot(dsp56k_t *d, uint32_t rx, unsigned rx_flags, unsigned *tx_flags);

/* SCI: a frame received on RXD (8 or 9 bits as SCR's format says) */
void dsp56k_sci_receive(dsp56k_t *d, uint16_t data);

/* Memory as the DSP sees it now (the OMR's map), without side effects:
 * peripherals and bus pages read 0 (peek) and are left alone (poke).
 */
uint32_t dsp56k_peek(const dsp56k_t *d, int space, uint16_t addr);
void dsp56k_poke(dsp56k_t *d, int space, uint16_t addr, uint32_t v);

/* An accumulator (0 A, 1 B) as a sign-extended 56-bit value, and back */
static inline int64_t dsp56k_acc(const dsp56k_t *d, int which)
{
    return (which ? d->b.v : d->a.v) >> 8;
}
void dsp56k_set_acc(dsp56k_t *d, int which, int64_t v56);

/* The instruction at P:addr as text, as Motorola's assembler writes it
 * ("MAC X0,Y0,A X:(R0)+,X0 Y:(R4)+,Y0"; upper case, $ hex) through
 * dsp56k_peek(); its length in words (1 or 2)
 */
int dsp56k_disassemble(const dsp56k_t *d, uint16_t addr, char *buf, int len);
int dsp56k_disassemble_words(uint32_t w0, uint32_t w1, uint16_t addr, char *buf, int len);

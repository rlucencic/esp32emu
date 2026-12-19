#pragma once

/*
 * The Western Digital WD33C93A SCSI bus interface controller, from WD's data
 * sheet (Nov 1990; esp32sgi's docs/hardware.md [WD]), as an initiator on a
 * bus of esp32emu's SCSI targets (scsi.h). Written for esp32sgi's IRIS
 * Indigo, moved here 2026-12-19 for esp32arc's Acorn SCSI card too:
 *
 * - indirect addressing (A0 = 0: the address register written, the
 *   auxiliary status read; A0 = 1: the register addressed, which then counts
 *   on except at the auxiliary status, command and data registers);
 * - the hardware reset and the Reset command (status 0x00, or 0x01 with
 *   advanced features), the interrupt (INT, cleared by reading the SCSI
 *   status register), a command written while INT or CIP is set ignored
 *   (LCI) but for Reset over a pending interrupt (taken, that interrupt
 *   cleared: Acorn's SCSI card's driver does it after the hardware reset),
 *   Abort, Disconnect, Assert ATN, Negate ACK, Set IDI;
 * - Select-With(out)-ATN (0x11, then the target's first REQ as a "service
 *   required" interrupt 0x8X), a selection nobody answers timing out after
 *   the timeout period register's time (0x42);
 * - Select-With(out)-ATN-And-Transfer (7.6.1): the Identify message (from
 *   the target LUN register and the source ID's ER bit), the CDB from
 *   registers 3-14 (6, 10 or 12 bytes by its group; the own ID register's
 *   CDB size for the others in advanced mode), the data phase for the
 *   transfer count's bytes (DPD checked in advanced mode), the status byte
 *   into the target LUN register, Command Complete; the command phase
 *   register's steps (0x10, 0x20, 0x3n, 0x46, 0x47, 0x50, 0x60), resumed
 *   from it when issued while connected; 0x16 at the end (with EDI clear a
 *   second interrupt, 0x85, as the bus goes free), the "terminated" 0x4X
 *   codes on an unexpected phase or disconnect;
 * - Transfer Info (7.5.6) in every phase: the transfer count's bytes (one
 *   with SBT or a zero count), "successful completion" 0x18 | the next
 *   phase, a Message In paused with ACK held (0x20) until Negate ACK, a
 *   phase change before the count's end terminated (0x48 | the phase);
 * - data phases through the DMA channel on DRQ/DACK (the control register's
 *   DMA mode bits not 0: the machine's dma() callback, which may move fewer
 *   bytes than asked, or none while its channel is stopped: the chip then
 *   waits for wd33c93_dma_ready()) or by the processor through the data
 *   register (polled I/O: DBR); the other phases, and a single-byte
 *   Transfer Info's byte in any mode (Acorn's SCSI card's driver), always
 *   through the data register.
 *
 * ATN through scsi_attention(): the target stays in MESSAGE OUT while it is
 * held (the PROM sends Identify and SDTR in one Transfer Info).
 *
 * Not here: being selected or reselected (target mode: the Wait-For-Select,
 * Reselect, Send and Receive commands give "invalid command" 0x40), a
 * target's disconnection in the middle of a command (esp32emu's targets
 * never disconnect), parity errors, synchronous transfers (the register is
 * kept; transfers time as asynchronous ones), Translate Address's spare
 * sector compensation.
 *
 * Times (ours: the data sheet gives none): a command's interpretation 4 us,
 * arbitration and selection 3 us, each byte on the bus 0.25 us (4 MB/s).
 *
 * No machine here: time is the machine's (`time_hz` units a second).
 */
#include <stdbool.h>
#include <stdint.h>
#include "scsi.h"

typedef struct {
    uint32_t clock_hz;              /* the CLK pin's frequency (the selection timeout counts it) */
    uint32_t time_hz;               /* the machine's time units a second */
    void *ctx;
    void (*irq)(void *ctx, bool on);    /* INTRQ (asserted: on) */
    /* The targets on the bus by SCSI ID (NULL, or not present: no answer) */
    scsi_target_t *bus[8];
    /* The DMA channel: to_memory, up to n bytes from buf taken; else up to
     * n bytes put into buf; the count moved (0: the channel isn't running
     * that way; wd33c93_dma_ready() when it is). NULL: no DMA channel
     */
    uint32_t (*dma)(void *ctx, bool to_memory, uint8_t *buf, uint32_t n);
    /* Tracing (NULL: none): a CDB sent to the target at `id`; an interrupt's
       status code as it comes due */
    void (*trace_cdb)(void *ctx, int id, const uint8_t *cdb, int len);
    void (*trace_int)(void *ctx, uint8_t status);
} wd33c93_config_t;

#define WD33C93_FIFO    512         /* bytes from a target waiting for the DMA channel (the chip's FIFO, larger) */

typedef struct {
    wd33c93_config_t cfg;
    uint8_t reg[32];
    uint8_t addr;                   /* the address register */
    uint8_t status;                 /* the SCSI status register */
    bool intr, lci, busy, eaf;
    uint8_t own_id;                 /* the bus ID taken at the last Reset */
    uint64_t cip_until;             /* CIP: the last command being interpreted */
    uint8_t done_status;            /* the interrupt to come */
    uint64_t done_at;               /* when (UINT64_MAX: none) */
    uint8_t follow;                 /* an interrupt to follow the next status read (0: none) */
    /* The bus */
    bool connected;                 /* connected as an initiator */
    scsi_target_t *t;               /* to this target */
    bool atn, ack;                  /* ATN asserted; ACK held after a Message In byte */
    bool req_seen;                  /* the target's present REQ reported */
    /* The Level II command under way (0xFF: none) */
    uint8_t cmd;
    bool selecting;                 /* a selection waiting for its timeout */
    uint8_t wait;                   /* what it waits for (WD_WAIT_*) */
    scsi_phase_t xphase;            /* Transfer Info: the phase it began in */
    uint32_t count;                 /* Transfer Info: bytes left */
    bool count_tc;                  /* ... counted in the transfer count register */
    uint8_t cdb[16];                /* Transfer Info: command bytes gathered */
    int cdb_n;
    uint8_t data;                   /* the data register */
    bool dbr;
    uint64_t cursor;                /* the command's time so far */
    uint16_t fifo_n, fifo_at;       /* data in waiting for the DMA channel */
    uint8_t fifo[WD33C93_FIFO];
} wd33c93_t;

enum { WD_WAIT_NONE, WD_WAIT_DMA, WD_WAIT_READ, WD_WAIT_WRITE };

void wd33c93_init(wd33c93_t *w, const wd33c93_config_t *cfg);
/* The MR- pin pulsed: a hardware reset (INT set when it's done) */
void wd33c93_reset(wd33c93_t *w, uint64_t now);
/* A host access, A0 = 0 or 1 */
uint8_t wd33c93_read(wd33c93_t *w, int a0, uint64_t now);
void wd33c93_write(wd33c93_t *w, int a0, uint8_t v, uint64_t now);
void wd33c93_sync(wd33c93_t *w, uint64_t now);
uint64_t wd33c93_next_event(const wd33c93_t *w);
/* The DMA channel can move bytes now (started, or given more buffers) */
void wd33c93_dma_ready(wd33c93_t *w, uint64_t now);
/* A data phase is waiting for the DMA channel */
static inline bool wd33c93_dma_waiting(const wd33c93_t *w)
{
    return w->wait == WD_WAIT_DMA;
}

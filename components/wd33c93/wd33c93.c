/*
 * The WD33C93A (wd33c93.h), from WD's data sheet: the register map (6.1),
 * the auxiliary status register (6.2.1), the address register's counting
 * (6.2.2), the timeout period (6.2.5: register = Tper(ms) x Fclk(MHz) / 80),
 * the CDB registers (6.2.6-6.2.12), the target LUN register (6.2.13), the
 * transfer count (6.2.16), the destination and source ID registers' bits
 * (6.2.17-18), the SCSI status codes (6.2.19), the reset conditions (6.3),
 * the commands and the states each is valid in (7.1-7.2), advanced mode
 * (7.3), the Level I commands (7.4), Select and Transfer Info (7.5),
 * Select-And-Transfer and its command phase register (7.6.1).
 */
#include <string.h>
#include "wd33c93.h"

enum {
    R_OWNID = 0x00, R_CONTROL = 0x01, R_TIMEOUT = 0x02, R_CDB = 0x03, R_TSECT = 0x03, R_THEADS = 0x04,
    R_TCYL = 0x05, R_LADDR = 0x07, R_SECTOR = 0x0B, R_HEAD = 0x0C, R_CYL = 0x0D, R_LUN = 0x0F, R_PHASE = 0x10,
    R_SYNC = 0x11, R_TC = 0x12, R_DEST = 0x15, R_SOURCE = 0x16, R_STATUS = 0x17, R_COMMAND = 0x18,
    R_DATA = 0x19, R_ASR = 0x1F,
};

enum {
    C_RESET = 0x00, C_ABORT = 0x01, C_ATN = 0x02, C_NACK = 0x03, C_DISC = 0x04, C_RESEL = 0x05,
    C_SEL_ATN = 0x06, C_SEL = 0x07, C_SAT_ATN = 0x08, C_SAT = 0x09, C_RESEL_RX = 0x0A, C_RESEL_TX = 0x0B,
    C_WAIT_SEL = 0x0C, C_SET_IDI = 0x0F, C_XLATE = 0x18, C_XFER = 0x20, C_NONE = 0xFF,
};

/* Times (ours: the data sheet gives none) */
#define CMD_US          4           /* a command interpreted (CIP) */
#define SEL_US          3           /* arbitration and selection */
#define BUS_RATE        4000000u    /* bytes a second on the bus (asynchronous) */
#define FOLLOW_US       1           /* an interrupt following a status read */
#define ABORT_SEL_US    200         /* Abort during a selection: "at least 200 us" (7.4.2) */

/* The status codes' MCI field: the phase a target requests (6.2.19) */
static uint8_t mci(scsi_phase_t p)
{
    switch (p) {
    case SCSI_PHASE_DATA_OUT: return 0;
    case SCSI_PHASE_DATA_IN: return 1;
    case SCSI_PHASE_COMMAND: return 2;
    case SCSI_PHASE_STATUS: return 3;
    case SCSI_PHASE_MSG_OUT: return 6;
    default: return 7;
    }
}

/* The phase the target requests */
static scsi_phase_t bus_phase(const wd33c93_t *w)
{
    return w->t->phase;
}

/* The ATN line: the target stays in (or goes to) MESSAGE OUT while it's
 * asserted (scsi_attention(); the PROM's SDTR after its Identify)
 */
static void set_atn(wd33c93_t *w, bool on)
{
    w->atn = on;
    if (w->connected && w->t) {
        scsi_attention(w->t, on);
    }
}

static uint64_t us(const wd33c93_t *w, uint64_t n)
{
    return n * (w->cfg.time_hz / 1000000u);
}

static uint64_t bytes_time(const wd33c93_t *w, uint32_t n)
{
    return (uint64_t)n * w->cfg.time_hz / BUS_RATE;
}

static uint32_t tc_get(const wd33c93_t *w)
{
    return (uint32_t)w->reg[R_TC] << 16 | (uint32_t)w->reg[R_TC + 1] << 8 | w->reg[R_TC + 2];
}

static void tc_set(wd33c93_t *w, uint32_t n)
{
    w->reg[R_TC] = (uint8_t)(n >> 16);
    w->reg[R_TC + 1] = (uint8_t)(n >> 8);
    w->reg[R_TC + 2] = (uint8_t)n;
}

static void set_irq(wd33c93_t *w, bool on)
{
    if (w->intr != on) {
        w->intr = on;
        if (w->cfg.irq) {
            w->cfg.irq(w->cfg.ctx, on);
        }
    }
}

/* The interrupt comes due: the status register takes its code, the Level II
 * command (BSY) is over
 */
static void finish(wd33c93_t *w)
{
    w->status = w->done_status;
    w->done_at = UINT64_MAX;
    w->busy = w->selecting = false;
    set_irq(w, true);
    if (w->cfg.trace_int) {
        w->cfg.trace_int(w->cfg.ctx, w->status);
    }
}

/* The command under way ends with this interrupt, at the command's time */
static void raise(wd33c93_t *w, uint8_t status)
{
    w->done_status = status;
    w->done_at = w->cursor;
    w->cmd = C_NONE;
    w->wait = WD_WAIT_NONE;
    if ((status & 0x08) && (status & 0xF0) != 0x00) {
        w->req_seen = true;                             /* (its MCI reports the target's REQ) */
    }
}

/* The bus released: the target's transaction (if any) dropped */
static void drop(wd33c93_t *w)
{
    if (w->connected && w->t && w->t->phase != SCSI_PHASE_FREE) {
        scsi_release(w->t);
    }
    w->connected = false;
    w->t = NULL;
    w->atn = w->ack = false;
    w->fifo_n = w->fifo_at = 0;
}

void wd33c93_sync(wd33c93_t *w, uint64_t now)
{
    if (now >= w->done_at) {
        finish(w);
    }
}

uint64_t wd33c93_next_event(const wd33c93_t *w)
{
    return w->done_at;
}

void wd33c93_init(wd33c93_t *w, const wd33c93_config_t *cfg)
{
    memset(w, 0, sizeof(*w));
    w->cfg = *cfg;
    w->done_at = UINT64_MAX;
    w->cmd = C_NONE;
}

static void clear_command(wd33c93_t *w)
{
    w->cmd = C_NONE;
    w->wait = WD_WAIT_NONE;
    w->selecting = false;
    w->dbr = false;
    w->follow = 0;
    w->cdb_n = 0;
}

void wd33c93_reset(wd33c93_t *w, uint64_t now)
{
    (void)now;
    drop(w);
    clear_command(w);
    w->reg[R_OWNID] = 0;                                /* (01-15 Hex and the command register kept) */
    w->reg[R_SOURCE] &= 0x0F;
    w->eaf = false;
    w->own_id = 0;
    w->lci = w->busy = false;
    w->cip_until = 0;
    w->done_status = 0x00;
    finish(w);                                          /* INT when the reset is done */
}

/* ---- The target's REQ while no command runs: a "service required"
 * interrupt (the first REQ after a selection, a REQ or the bus going free
 * after Negate ACK) ---- */

static void idle_bus(wd33c93_t *w, uint64_t at)
{
    if (!w->connected || w->cmd != C_NONE || w->busy || w->ack || w->intr || w->done_at != UINT64_MAX) {
        return;
    }
    if (w->t->phase == SCSI_PHASE_FREE) {
        drop(w);
        w->done_status = 0x85;                          /* a disconnect has occurred */
        w->done_at = at;
    } else if (!w->req_seen) {
        w->req_seen = true;
        w->done_status = (uint8_t)(0x88 | mci(bus_phase(w)));
        w->done_at = at;
    }
}

/* ---- The data phase: through the DMA channel or the data register ---- */

static uint32_t left(const wd33c93_t *w)
{
    return w->cmd == C_XFER ? w->count : tc_get(w);
}

static void took(wd33c93_t *w, uint32_t n)
{
    if (w->cmd != C_XFER) {
        tc_set(w, tc_get(w) - n);
    } else {
        w->count -= n;
        if (w->count_tc) {
            tc_set(w, tc_get(w) - n);
        }
    }
    w->cursor += bytes_time(w, n);
}

/* Moves the data phase's bytes until the count's end or the target leaves
 * the phase (data in: its bytes delivered); false while waiting for the DMA
 * channel or the processor
 */
static bool data_phase(wd33c93_t *w, scsi_phase_t ph)
{
    scsi_target_t *t = w->t;
    /* A single-byte Transfer Info (SBT, or a zero count) goes through the
     * data register whatever the DMA mode: Acorn's SCSI card's driver pads
     * a write's last block so (its DMA channel masked, the control register
     * in burst mode), and Arculator takes single bytes in so
     */
    bool dma = (w->reg[R_CONTROL] >> 5) != 0 && w->cfg.dma && (w->cmd != C_XFER || w->count_tc);
    if (ph == SCSI_PHASE_DATA_IN) {
        for (;;) {
            if (w->fifo_n) {
                if (dma) {
                    uint32_t k = w->cfg.dma(w->cfg.ctx, true, w->fifo + w->fifo_at, w->fifo_n);
                    if (k == 0) {
                        w->wait = WD_WAIT_DMA;
                        return false;
                    }
                    w->fifo_at = (uint16_t)(w->fifo_at + k);
                    w->fifo_n = (uint16_t)(w->fifo_n - k);
                    continue;
                }
                if (w->dbr) {                           /* the last byte not read yet */
                    w->wait = WD_WAIT_READ;
                    return false;
                }
                w->data = w->fifo[w->fifo_at++];
                w->fifo_n--;
                w->dbr = true;
                if (w->fifo_n || (left(w) && t->phase == ph)) {
                    w->wait = WD_WAIT_READ;
                    return false;
                }
                return true;                            /* (the last byte in the data register: no wait) */
            }
            if (left(w) == 0 || t->phase != ph) {
                return true;
            }
            uint32_t n = left(w);
            n = dma ? (n < WD33C93_FIFO ? n : WD33C93_FIFO) : 1;
            w->fifo_at = 0;
            w->fifo_n = (uint16_t)scsi_data_in(t, w->fifo, n);
            if (w->fifo_n == 0) {
                return true;                            /* (a read error: the target goes to its status) */
            }
            took(w, w->fifo_n);
        }
    }
    for (;;) {                                          /* data out */
        if (left(w) == 0 || t->phase != ph) {
            return true;
        }
        if (dma) {
            uint32_t n = left(w), d = scsi_data_left(t);
            n = n < d ? n : d;
            n = n < WD33C93_FIFO ? n : WD33C93_FIFO;
            uint32_t k = w->cfg.dma(w->cfg.ctx, false, w->fifo, n);
            if (k == 0) {
                w->wait = WD_WAIT_DMA;
                return false;
            }
            took(w, scsi_data_out(t, w->fifo, k));
        } else {
            if (w->wait != WD_WAIT_WRITE || w->dbr) {   /* DBR: ready for the processor's byte */
                w->dbr = true;
                w->wait = WD_WAIT_WRITE;
                return false;
            }
            w->wait = WD_WAIT_NONE;
            took(w, scsi_data_out(t, &w->data, 1));
        }
    }
}

/* ---- Select-And-Transfer (7.6.1) ---- */

/* An unexpected phase: "terminated" with the phase requested (bus free: an
 * unexpected disconnect)
 */
static void unexpected(wd33c93_t *w, scsi_phase_t ph)
{
    if (ph == SCSI_PHASE_FREE) {
        drop(w);
        raise(w, 0x41);
    } else {
        raise(w, (uint8_t)(0x48 | mci(ph)));
    }
}

/* The CDB's length by its group: 0 six bytes, 1 ten, 5 twelve; the others
 * the own ID register's CDB size in advanced mode, else six (7.3.2)
 */
static int sat_cdb_length(const wd33c93_t *w)
{
    switch (w->reg[R_CDB] >> 5) {
    case 0: return 6;
    case 1: return 10;
    case 5: return 12;
    default: {
        int n = w->eaf ? (w->reg[R_OWNID] & 0x0F) : 6;
        return n >= 1 && n <= 12 ? n : 6;
    }
    }
}

/* A Message In where a disconnection may come (after the command or the
 * data): Save Data Pointer pauses (0x21), Disconnect waits for the target's
 * reselection; anything else ends the command with the message in the data
 * register and ACK held (ours: "terminated", 0x4F)
 */
static void sat_disconnect_message(wd33c93_t *w)
{
    uint8_t m = scsi_message_in(w->t);
    w->cursor += bytes_time(w, 1);
    if (m == 0x02) {
        w->reg[R_PHASE] = 0x41;
        raise(w, 0x21);
    } else if (m == 0x04) {
        w->reg[R_PHASE] = 0x42;
        if (w->t->phase == SCSI_PHASE_FREE) {
            w->reg[R_PHASE] = 0x43;
            drop(w);
            if (w->reg[R_CONTROL] & 0x04) {
                raise(w, 0x85);                         /* IDI: the intermediate disconnect interrupt */
            } else {
                w->cmd = C_NONE;                        /* (waits for a reselection: esp32emu's targets never) */
            }
        }
    } else {
        w->data = m;
        w->ack = true;
        raise(w, 0x4F);
    }
}

static void sat(wd33c93_t *w)
{
    scsi_target_t *t = w->t;
    for (;;) {
        uint8_t cp = w->reg[R_PHASE];
        scsi_phase_t ph = bus_phase(w);
        if (cp == 0x60) {                               /* resumed after Command Complete */
            drop(w);
            raise(w, 0x16);
            return;
        }
        if (ph == SCSI_PHASE_FREE) {
            unexpected(w, ph);
            return;
        }
        if (cp < 0x20 && w->cmd == C_SAT_ATN) {        /* selected: the Identify message out */
            if (ph != SCSI_PHASE_MSG_OUT) {
                unexpected(w, ph);
                return;
            }
            set_atn(w, false);                          /* (negated as the Identify goes) */
            scsi_message_out(t, (uint8_t)(0x80 | (w->reg[R_SOURCE] & 0x80 ? 0x40 : 0) | (w->reg[R_LUN] & 7)));
            w->cursor += bytes_time(w, 1);
            w->reg[R_PHASE] = 0x20;
            continue;
        }
        if (cp <= 0x30) {                               /* the command phase */
            if (ph != SCSI_PHASE_COMMAND) {
                unexpected(w, ph);
                return;
            }
            int len = sat_cdb_length(w);
            w->reg[R_PHASE] = 0x30;
            if (w->cfg.trace_cdb) {
                w->cfg.trace_cdb(w->cfg.ctx, w->reg[R_DEST] & 7, &w->reg[R_CDB], len);
            }
            scsi_command(t, &w->reg[R_CDB], len);
            w->cursor += bytes_time(w, (uint32_t)len);
            w->reg[R_PHASE] = (uint8_t)(0x30 + len);
            continue;
        }
        if (cp < 0x46) {                                /* after the command (or resumed): data, status, Message In */
            if (ph == SCSI_PHASE_DATA_IN || ph == SCSI_PHASE_DATA_OUT) {
                bool in = ph == SCSI_PHASE_DATA_IN;
                if (tc_get(w) == 0 || (w->eaf && ((w->reg[R_DEST] & 0x40) != 0) != in)) {
                    unexpected(w, ph);
                    return;
                }
                if (!data_phase(w, ph)) {
                    return;
                }
                if (tc_get(w) == 0) {
                    w->reg[R_PHASE] = 0x46;
                    continue;
                }
                unexpected(w, t->phase);                /* the target left the phase first */
                return;
            }
            if (ph == SCSI_PHASE_MSG_IN) {
                sat_disconnect_message(w);
                if (w->cmd == C_NONE) {
                    return;
                }
                continue;
            }
            if (ph != SCSI_PHASE_STATUS) {
                unexpected(w, ph);
                return;
            }
            w->reg[R_PHASE] = 0x46;
            continue;
        }
        if (cp < 0x50) {                                /* 0x46, 0x47: the status phase */
            if (ph == SCSI_PHASE_MSG_IN && cp == 0x46) {
                sat_disconnect_message(w);
                if (w->cmd == C_NONE) {
                    return;
                }
                continue;
            }
            if (ph != SCSI_PHASE_STATUS) {
                unexpected(w, ph);
                return;
            }
            w->reg[R_PHASE] = 0x47;
            w->reg[R_LUN] = scsi_status(t);             /* the status byte, in the target LUN register */
            w->cursor += bytes_time(w, 1);
            w->reg[R_PHASE] = 0x50;
            continue;
        }
        /* 0x50: Command Complete expected */
        if (ph != SCSI_PHASE_MSG_IN) {
            unexpected(w, ph);
            return;
        }
        uint8_t m = scsi_message_in(t);
        w->cursor += bytes_time(w, 1);
        if (m != 0x00) {
            w->data = m;
            w->ack = true;
            raise(w, 0x4F);                             /* (ours, as above) */
            return;
        }
        w->reg[R_PHASE] = 0x60;
        if (t->phase == SCSI_PHASE_FREE) {
            drop(w);
        }
        raise(w, 0x16);
        if (!(w->reg[R_CONTROL] & 0x08)) {
            w->follow = 0x85;                           /* EDI clear: another interrupt as the bus goes free */
        }
        return;
    }
}

/* ---- Transfer Info (7.5.6) ---- */

static void xfer(wd33c93_t *w)
{
    scsi_target_t *t = w->t;
    scsi_phase_t ph = w->xphase;
    switch (ph) {
    case SCSI_PHASE_DATA_IN:
    case SCSI_PHASE_DATA_OUT:
        if (!data_phase(w, ph)) {
            return;
        }
        break;
    case SCSI_PHASE_COMMAND:
    case SCSI_PHASE_MSG_OUT:                            /* the processor's bytes through the data register */
        while (w->count && bus_phase(w) == ph) {
            if (w->wait != WD_WAIT_WRITE || w->dbr) {
                w->dbr = true;
                w->wait = WD_WAIT_WRITE;
                return;
            }
            w->wait = WD_WAIT_NONE;
            if (ph == SCSI_PHASE_MSG_OUT) {
                if (w->count == 1) {
                    set_atn(w, false);                  /* negated before the last byte (7.4.4) */
                }
                took(w, 1);
                scsi_message_out(t, w->data);
            } else {
                took(w, 1);
                w->cdb[w->cdb_n++] = w->data;
                int need = scsi_cdb_length(w->cdb[0]);
                if (w->cdb_n >= (need ? need : 6) || w->cdb_n == (int)sizeof(w->cdb)) {
                    if (w->cfg.trace_cdb) {
                        w->cfg.trace_cdb(w->cfg.ctx, w->reg[R_DEST] & 7, w->cdb, w->cdb_n);
                    }
                    scsi_command(t, w->cdb, w->cdb_n);
                    w->cdb_n = 0;
                }
            }
        }
        break;
    case SCSI_PHASE_STATUS:
    case SCSI_PHASE_MSG_IN:                             /* bytes for the processor in the data register */
        while (w->count && t->phase == ph) {
            if (w->dbr) {
                w->wait = WD_WAIT_READ;
                return;
            }
            w->wait = WD_WAIT_NONE;
            w->data = ph == SCSI_PHASE_STATUS ? scsi_status(t) : scsi_message_in(t);
            w->dbr = true;
            took(w, 1);
            if (ph == SCSI_PHASE_MSG_IN && (w->count == 0 || t->phase != ph)) {
                w->ack = true;                          /* paused with ACK held: the processor accepts it */
                raise(w, 0x20);
                return;
            }
        }
        break;
    default:
        break;
    }
    /* The bytes went, or the target moved on first: the next REQ is reported */
    if (t->phase == SCSI_PHASE_FREE) {
        drop(w);
        raise(w, 0x41);
    } else {
        raise(w, (uint8_t)((w->count == 0 ? 0x18 : 0x48) | mci(bus_phase(w))));
    }
}

static void run(wd33c93_t *w)
{
    if (w->cmd == C_SAT_ATN || w->cmd == C_SAT) {
        sat(w);
    } else if (w->cmd == C_XFER) {
        xfer(w);
    }
}

void wd33c93_dma_ready(wd33c93_t *w, uint64_t now)
{
    if (w->wait == WD_WAIT_DMA) {
        w->wait = WD_WAIT_NONE;
        w->cursor = w->cursor > now ? w->cursor : now;
        run(w);
    }
}

/* ---- Commands ---- */

/* Selection of the destination ID: the target answers or the timeout comes
 * (the timeout period register's value x 80 / Fclk(MHz) ms; 0: never)
 */
/* A selection nobody answers: the timeout comes after the timeout period
 * register's value x 80 / Fclk(MHz) ms (0: never), status 0x42
 */
static void sel_timeout(wd33c93_t *w, uint64_t now)
{
    uint32_t to = w->reg[R_TIMEOUT];
    w->busy = w->selecting = true;
    w->done_status = 0x42;
    w->done_at = to ? now + (uint64_t)to * 80u * 1000u * (w->cfg.time_hz / 1000000u) / (w->cfg.clock_hz / 1000000u)
                    : UINT64_MAX;
    w->cmd = C_NONE;
}

/* Selection of the destination ID: the target answers or the timeout comes */
static bool select_target(wd33c93_t *w, bool atn, uint64_t now)
{
    uint8_t id = w->reg[R_DEST] & 7;
    scsi_target_t *t = w->cfg.bus[id];
    w->busy = true;
    if (id != w->own_id && t && scsi_select(t, atn)) {
        w->connected = true;
        w->t = t;
        set_atn(w, atn);
        w->ack = false;
        w->req_seen = false;
        w->dbr = false;
        w->cursor += us(w, SEL_US);
        return true;
    }
    sel_timeout(w, now);
    return false;
}

static void command(wd33c93_t *w, uint8_t cmd, uint64_t now)
{
    uint8_t c = cmd & 0x7F;
    bool level1 = c <= C_DISC || c == C_SET_IDI;
    if (c == C_RESET && w->intr && now >= w->cip_until) {
        /* The Reset command over a pending interrupt (the data sheet: the
         * host "should never" write a command with INT set; LCI is for one
         * issued just as an interrupt comes): it starts again from nothing,
         * that interrupt too. Acorn's SCSI expansion card's driver resets
         * the chip this way 0.3 ms after its hardware reset, without reading
         * the status; MAME and Arculator take it so
         */
        w->follow = 0;
        set_irq(w, false);
    }
    if (w->intr || now < w->cip_until || (w->busy && !level1)) {
        w->lci = true;                                  /* ignored: the status must be read first, or a Level II command runs */
        return;
    }
    w->lci = false;
    w->reg[R_COMMAND] = cmd;
    w->cip_until = now + us(w, CMD_US);
    w->cursor = w->cip_until;
    if (!level1 && !w->busy) {
        w->done_at = UINT64_MAX;                        /* (a following interrupt not yet given: the command reports instead) */
        w->follow = 0;
    }
    switch (c) {
    case C_RESET:
        drop(w);
        clear_command(w);
        w->eaf = (w->reg[R_OWNID] & 0x08) != 0;
        w->own_id = w->reg[R_OWNID] & 7;
        memset(&w->reg[R_CONTROL], 0, 0x16);            /* 01-16 Hex */
        w->reg[R_COMMAND] = 0;
        w->busy = false;
        w->done_status = w->eaf ? 0x01 : 0x00;
        w->done_at = w->cip_until;
        break;
    case C_ABORT:
        if (w->selecting) {                             /* nobody answered: the bus free, paused/aborted */
            w->done_status = 0x22;
            w->done_at = now + us(w, ABORT_SEL_US);
        } else if (w->cmd != C_NONE && w->connected) {  /* a transfer stopped where it is */
            w->fifo_n = 0;
            raise(w, (uint8_t)(0x28 | mci(bus_phase(w))));
        }
        break;
    case C_ATN:
        if (w->connected) {
            set_atn(w, true);                           /* (the target goes to MESSAGE OUT before its command) */
        }
        break;
    case C_NACK:
        if (w->connected && w->ack) {
            w->ack = false;
            w->dbr = false;
            idle_bus(w, w->cursor);
        }
        break;
    case C_DISC:
        if (w->connected) {                             /* the bus released at once, no interrupt */
            drop(w);
            clear_command(w);
            w->busy = false;
            w->done_at = UINT64_MAX;
        }
        /* Level 1 Disconnect never raises an interrupt, even when already
         * disconnected (WD33C93A §6.2.15; IP20 PROM issues Disconnect after
         * selection timeouts and treats a 0x40 interrupt as a phase error). */
        break;
    case C_SEL_ATN:
    case C_SEL:
        if (w->connected) {
            w->done_status = 0x40;
            w->done_at = w->cip_until;
            break;
        }
        if (select_target(w, c == C_SEL_ATN, now)) {
            raise(w, 0x11);                             /* connected as an initiator; the first REQ follows */
        }
        break;
    case C_SAT_ATN:
    case C_SAT:
        w->busy = true;
        w->cmd = c;
        if (!w->connected) {
            w->reg[R_PHASE] = 0x00;
            if (!select_target(w, c == C_SAT_ATN, now)) {
                break;                                  /* (the command phase register stays 0: no selection) */
            }
            w->cmd = c;
            w->reg[R_PHASE] = 0x10;
        } else if (w->reg[R_PHASE] == 0x00) {
            w->reg[R_PHASE] = 0x10;                     /* (resumed with no progress: ours, from the selection) */
        }
        w->ack = w->dbr = false;                        /* (the resumes' implied Negate ACK) */
        sat(w);
        break;
    case C_RESEL:
    case C_RESEL_RX:
    case C_RESEL_TX:                                    /* reselection: the bus holds targets only, none answers */
        if (w->connected) {
            w->done_status = 0x40;
            w->done_at = w->cip_until;
            break;
        }
        sel_timeout(w, now);
        break;
    case C_WAIT_SEL:                                    /* nobody selects us */
        w->busy = true;
        break;
    case C_SET_IDI:
        w->reg[R_CONTROL] |= 0x04;
        break;
    case C_XLATE: {
        uint32_t spt = w->reg[R_TSECT], heads = w->reg[R_THEADS];
        uint32_t cyls = (uint32_t)w->reg[R_TCYL] << 8 | w->reg[R_TCYL + 1];
        uint32_t la = (uint32_t)w->reg[R_LADDR] << 24 | (uint32_t)w->reg[R_LADDR + 1] << 16 |
                      (uint32_t)w->reg[R_LADDR + 2] << 8 | w->reg[R_LADDR + 3];
        if (spt == 0 || heads == 0 || la / (spt * heads) >= cyls) {
            w->done_status = 0x45;
        } else {
            uint32_t cyl = la / (spt * heads), rem = la % (spt * heads);
            w->reg[R_SECTOR] = (uint8_t)(rem % spt);
            w->reg[R_HEAD] = (uint8_t)(rem / spt);
            w->reg[R_CYL] = (uint8_t)(cyl >> 8);
            w->reg[R_CYL + 1] = (uint8_t)cyl;
            w->done_status = 0x15;
        }
        w->done_at = w->cip_until;
        break;
    }
    case C_XFER:
        if (!w->connected) {
            w->done_status = 0x40;
            w->done_at = w->cip_until;
            break;
        }
        w->busy = true;
        w->cmd = C_XFER;
        w->ack = false;
        w->req_seen = false;
        w->dbr = false;
        w->wait = WD_WAIT_NONE;
        w->xphase = bus_phase(w);
        if (w->xphase == SCSI_PHASE_FREE) {
            drop(w);
            raise(w, 0x41);
            break;
        }
        w->count_tc = !(cmd & 0x80) && tc_get(w) != 0;  /* SBT or a zero count: one byte */
        w->count = w->count_tc ? tc_get(w) : 1;
        if (w->xphase == SCSI_PHASE_COMMAND) {
            w->cdb_n = 0;
        }
        xfer(w);
        break;
    default:                                            /* a target's command: target mode isn't emulated */
        w->done_status = 0x40;
        w->done_at = w->cip_until;
        break;
    }
}

uint8_t wd33c93_read(wd33c93_t *w, int a0, uint64_t now)
{
    wd33c93_sync(w, now);
    uint8_t r = a0 ? w->addr : R_ASR;
    uint8_t v;
    switch (r) {
    case R_ASR:
        v = (uint8_t)((w->intr ? 0x80 : 0) | (w->lci ? 0x40 : 0) | (w->busy ? 0x20 : 0) |
                      (now < w->cip_until ? 0x10 : 0) | (w->dbr ? 0x01 : 0));
        break;
    case R_STATUS:
        v = w->status;
        if (w->intr) {
            set_irq(w, false);                          /* reading the status clears INTRQ */
            if (w->follow) {
                w->done_status = w->follow;
                w->done_at = now + us(w, FOLLOW_US);
                w->follow = 0;
            } else {
                idle_bus(w, now + us(w, FOLLOW_US));
            }
        }
        break;
    case R_DATA:
        v = w->data;
        if (w->dbr && w->wait != WD_WAIT_WRITE) {       /* a byte for the processor taken */
            w->dbr = false;
            if (w->wait == WD_WAIT_READ) {
                w->wait = WD_WAIT_NONE;
                w->cursor = w->cursor > now ? w->cursor : now;
                run(w);
            }
        }
        break;
    case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E:
        v = 0xFF;                                       /* an undefined register: all ones */
        break;
    default:
        v = w->reg[r & 0x1F];
        break;
    }
    if (a0 && r != R_ASR && r != R_COMMAND && r != R_DATA) {
        w->addr = (uint8_t)((w->addr + 1) & 0x1F);
    }
    return v;
}

void wd33c93_write(wd33c93_t *w, int a0, uint8_t v, uint64_t now)
{
    wd33c93_sync(w, now);
    if (!a0) {
        w->addr = v & 0x1F;
        return;
    }
    uint8_t r = w->addr;
    switch (r) {
    case R_COMMAND:
        command(w, v, now);
        break;
    case R_STATUS: case R_ASR: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E:
        break;                                          /* (read only, undefined) */
    case R_DATA:
        w->data = v;
        if (w->wait == WD_WAIT_WRITE && w->dbr) {       /* the byte the chip was ready for */
            w->dbr = false;
            w->cursor = w->cursor > now ? w->cursor : now;
            run(w);
        }
        break;
    default:
        w->reg[r] = v;
        break;
    }
    if (r != R_ASR && r != R_COMMAND && r != R_DATA) {
        w->addr = (uint8_t)((w->addr + 1) & 0x1F);
    }
}

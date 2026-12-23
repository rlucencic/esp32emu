#pragma once

/*
 * SCSI targets for the machines' host adapters: a direct-access disk, a
 * CD-ROM and a removable direct-access drive (the SCSI floppies of SGI's
 * workstations) on raw images, and a sequential-access tape drive on a
 * SIMH .tap image (the Amiga 3000's A3070, for Amix's installation tape:
 * 512-byte blocks and filemarks, never written), all through the
 * machine's callbacks. Platform independent; one scsi_target_t a SCSI ID.
 * Written from the SCSI-2 standard (X3.131-1994): the command set, sense
 * data, mode pages.
 *
 * The adapter (the Sun's NCR 53C90, the SGI's WD33C93A, ...) owns the bus
 * phases' signals and timing; it talks to a target a transaction at a time:
 *
 *   scsi_select()         the target answers its ID (false: no one there,
 *                         the adapter's selection times out)
 *   scsi_message_out()    the messages after selection with ATN (IDENTIFY:
 *                         its LUN; the target never disconnects); while
 *                         the adapter says ATN is held (scsi_attention()),
 *                         the target stays in MESSAGE OUT for more
 *   scsi_command()        the CDB (scsi_cdb_length() says how many bytes
 *                         the opcode takes); the next phase comes back
 *   scsi_data_in()/out()  the data phase's bytes, as many at a time as the
 *                         adapter likes, until t->phase moves on
 *   scsi_status()         the status byte; then scsi_message_in() gives
 *                         COMMAND COMPLETE and the bus is free
 *
 * Errors follow the standard: CHECK CONDITION, then REQUEST SENSE gives the
 * sense key and code (a medium change or a bus reset: UNIT ATTENTION once).
 * A LUN other than 0 answers INQUIRY as not present (qualifier 3) and
 * everything else with ILLEGAL REQUEST / LOGICAL UNIT NOT SUPPORTED.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SCSI_NONE = 0,          /* no device at this ID */
    SCSI_DISK,              /* direct access, fixed */
    SCSI_CDROM,             /* CD-ROM: read only, removable, READ TOC */
    SCSI_REMOVABLE,         /* direct access, removable (a SCSI floppy drive) */
    SCSI_TAPE,              /* sequential access (a QIC cartridge drive): a SIMH .tap image */
} scsi_type_t;

typedef enum {
    SCSI_PHASE_FREE = 0,    /* bus free: the transaction is over */
    SCSI_PHASE_MSG_OUT,     /* after selection with ATN */
    SCSI_PHASE_COMMAND,
    SCSI_PHASE_DATA_IN,     /* target to initiator */
    SCSI_PHASE_DATA_OUT,    /* initiator to target */
    SCSI_PHASE_STATUS,
    SCSI_PHASE_MSG_IN,
} scsi_phase_t;

/* Status bytes */
#define SCSI_GOOD               0x00
#define SCSI_CHECK_CONDITION    0x02
#define SCSI_BUSY               0x08
#define SCSI_RESERVATION_CONFLICT 0x18

/* Sense keys */
#define SCSI_SENSE_NONE             0x0
#define SCSI_SENSE_NOT_READY        0x2
#define SCSI_SENSE_MEDIUM_ERROR     0x3
#define SCSI_SENSE_ILLEGAL_REQUEST  0x5
#define SCSI_SENSE_UNIT_ATTENTION   0x6
#define SCSI_SENSE_DATA_PROTECT     0x7
#define SCSI_SENSE_BLANK_CHECK      0x8
#define SCSI_SENSE_ABORTED_COMMAND  0xB

/* The image: bytes at an offset; false on an I/O error (MEDIUM ERROR) */
typedef struct {
    bool (*read)(void *ctx, uint64_t offset, void *buf, uint32_t bytes);
    bool (*write)(void *ctx, uint64_t offset, const void *buf, uint32_t bytes);
    void *ctx;
} scsi_io_t;

/* What the machine says the drive is */
typedef struct {
    scsi_type_t type;
    /* INQUIRY's strings (padded with spaces: 8, 16 and 4 characters); the
     * machines' drivers and format tables recognise drives by them
     */
    const char *vendor, *product, *revision;
    /* Logical block size: 512 for disks; CD-ROMs too on Sun's and SGI's
     * machines (their drives were set to 512, the standard's is 2048: a
     * MODE SELECT block descriptor changes it, 512 or 2048)
     */
    uint32_t block;
    /* Geometry for the mode pages 3 and 4 (format tables, IRIX's fx);
     * 0: worked out from the image's size (heads 8 or 16, sectors 32 or 63)
     */
    uint32_t cylinders;
    uint16_t heads, sectors;
    uint16_t rpm;           /* page 4 (0: 3600) */
    /* INQUIRY's ANSI version: 1 SCSI-1/CCS, 2 SCSI-2 (0: 2) */
    uint8_t ansi;
} scsi_drive_t;

typedef struct {
    scsi_drive_t drive;
    scsi_io_t io;
    uint64_t bytes;             /* the image's size, 0: no medium */
    bool write_protected;
    uint32_t block;             /* the logical block size now (MODE SELECT) */

    /* The transaction */
    scsi_phase_t phase;
    uint8_t lun;
    bool atn_identified;
    uint8_t msg_buf[8];         /* an extended or two-byte message coming in */
    int msg_len;
    bool msg_then_command;      /* MESSAGE REJECT sent before the command */
    bool atn;                   /* the initiator holds ATN (scsi_attention()) */
    uint8_t cdb[16];
    int cdb_len;
    uint8_t status;
    uint8_t message;            /* COMMAND COMPLETE (0) */

    /* The data phase: from the image (READ, WRITE: offset, bytes left) or
     * from buf (the small replies and parameter lists)
     */
    bool data_image;
    uint64_t data_offset;
    uint32_t data_left, data_len;
    uint8_t buf[1024];

    /* Sense data for REQUEST SENSE */
    uint8_t sense_key, asc, ascq;
    bool sense_valid;
    uint32_t sense_info;
    bool unit_attention;        /* a medium change or reset to report */
    uint8_t ua_asc;             /* its code: $29 power on/reset, $28 medium changed */
    bool prevent_removal;

    /* Time the last command would take on the drive (seek, rotation,
     * transfer), microseconds: adapters may hold its completion back
     */
    uint32_t busy_us;

    /* Counters for status pages */
    uint32_t reads, writes;

    /* A tape (SCSI_TAPE): where it stands in its SIMH .tap image (records
     * framed by their 32-bit little-endian lengths, 0 a filemark, all ones
     * or the image's end the end of the data). A fixed-block READ takes a
     * file's records as one stream of blocks; a variable one a record.
     */
    uint64_t tape_pos;          /* the next record's or mark's header */
    uint64_t tape_rec_data;     /* the current record's next byte */
    uint32_t tape_rec_left;     /* its bytes still to read (0: at tape_pos) */
    uint64_t tape_rec_next;     /* the header after the current record */
    bool tape_mark_after;       /* the data phase ends at a filemark: past it then */
    bool tape_drop_rest;        /* a variable READ shorter than its record: the rest skipped */
    uint8_t sense_flags;        /* REQUEST SENSE byte 2's FILEMARK $80, EOM $40, ILI $20 */
} scsi_target_t;

/* Empty, no device */
void scsi_init(scsi_target_t *t);
/* A drive at this ID (its medium: scsi_medium()) */
void scsi_attach(scsi_target_t *t, const scsi_drive_t *drive);
/* The medium: an image of `bytes` (0, io ignored: none; removing it from a
 * CD-ROM or removable drive raises UNIT ATTENTION, as does a new one)
 */
void scsi_medium(scsi_target_t *t, const scsi_io_t *io, uint64_t bytes, bool write_protected);
/* SCSI bus reset: transactions dropped, UNIT ATTENTION, CD-ROMs back to their block size */
void scsi_bus_reset(scsi_target_t *t);
/* The initiator lets the bus go (its chip reset, a disconnect): the
 * transaction dropped, nothing else (no UNIT ATTENTION)
 */
void scsi_release(scsi_target_t *t);

static inline bool scsi_present(const scsi_target_t *t)
{
    return t->drive.type != SCSI_NONE;
}

/* The CDB's length by its opcode's group: 6, 10, 12 (0: a vendor group the
 * targets don't take: 6 bytes are read and the command refused)
 */
int scsi_cdb_length(uint8_t opcode);

/* Selection: true if the target answers (it's present); the next phase is
 * MSG_OUT with ATN, else COMMAND
 */
bool scsi_select(scsi_target_t *t, bool atn);
/* A message byte from the initiator (IDENTIFY $80-$FF: the LUN; ABORT $06,
 * BUS DEVICE RESET $0C: bus free; extended messages (SDTR, WDTR) and others
 * not supported: MESSAGE REJECT in a MESSAGE IN phase, scsi_message_in()
 * then goes on to COMMAND). Then COMMAND, or MESSAGE OUT again while ATN
 * is held.
 */
void scsi_message_out(scsi_target_t *t, uint8_t message);
/* The initiator's ATN line (an adapter that never calls this: ATN drops
 * after each message): held, the target goes to MESSAGE OUT before the
 * command and stays there between messages
 */
void scsi_attention(scsi_target_t *t, bool asserted);
/* The whole CDB (len bytes): runs it; returns the next phase */
scsi_phase_t scsi_command(scsi_target_t *t, const uint8_t *cdb, int len);
/* Data in: up to max bytes into dst, their number; at the phase's end
 * t->phase becomes STATUS
 */
uint32_t scsi_data_in(scsi_target_t *t, uint8_t *dst, uint32_t max);
/* Data out: n bytes from src, those taken; at the end the command
 * completes (written, mode parameters taken) and t->phase becomes STATUS
 */
uint32_t scsi_data_out(scsi_target_t *t, const uint8_t *src, uint32_t n);
/* The bytes the data phase still wants or has */
static inline uint32_t scsi_data_left(const scsi_target_t *t)
{
    return t->data_left;
}
/* Status: the byte; then MSG_IN */
uint8_t scsi_status(scsi_target_t *t);
/* Message in: COMMAND COMPLETE, then bus free (or MESSAGE REJECT, then
 * COMMAND)
 */
uint8_t scsi_message_in(scsi_target_t *t);

/* The geometry the mode pages give (the drive's or the worked out one) */
void scsi_geometry(const scsi_target_t *t, uint32_t *cylinders, uint16_t *heads, uint16_t *sectors);

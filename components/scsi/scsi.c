/*
 * SCSI targets (scsi.h): a disk, a CD-ROM, a removable drive on raw images,
 * a tape drive on a SIMH .tap image. From the SCSI-2 standard
 * (X3.131-1994): the commands of the direct-access (§9), sequential-access
 * (§10) and CD-ROM (§14) device models and those all devices share (§8),
 * sense data (§8.2.14), mode parameters (§8.3.3, §9.3.3, §10.3.3, §14.3.3).
 */
#include <string.h>
#include "scsi.h"

/* Additional sense codes */
#define ASC_NO_SENSE            0x00
#define ASC_WRITE_ERROR         0x0C
#define ASC_READ_ERROR          0x11
#define ASC_INVALID_OPCODE      0x20
#define ASC_LBA_OUT_OF_RANGE    0x21
#define ASC_INVALID_FIELD_CDB   0x24
#define ASC_LUN_NOT_SUPPORTED   0x25
#define ASC_INVALID_FIELD_PARAM 0x26
#define ASC_WRITE_PROTECTED     0x27
#define ASC_MEDIUM_CHANGED      0x28
#define ASC_RESET               0x29
#define ASC_SAVING_NOT_SUPPORTED 0x39
#define ASC_NO_MEDIUM           0x3A
/* (ASC 00 with these ASCQs: a tape's positions) */
#define ASCQ_FILEMARK           0x01
#define ASCQ_END_OF_PARTITION   0x02
#define ASCQ_BEGINNING          0x04
#define ASCQ_END_OF_DATA        0x05

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put24(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t get24(const uint8_t *p)
{
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* Space-padded INQUIRY field */
static void pad(uint8_t *dst, const char *s, int n)
{
    int i = 0;
    for (; s && s[i] && i < n; i++) {
        dst[i] = (uint8_t)s[i];
    }
    for (; i < n; i++) {
        dst[i] = ' ';
    }
}

void scsi_init(scsi_target_t *t)
{
    memset(t, 0, sizeof(*t));
}

void scsi_attach(scsi_target_t *t, const scsi_drive_t *drive)
{
    scsi_init(t);
    t->drive = *drive;
    if (t->drive.block == 0) {
        t->drive.block = 512;
    }
    if (t->drive.ansi == 0) {
        t->drive.ansi = 2;
    }
    t->block = t->drive.block;
    t->unit_attention = drive->type != SCSI_NONE;     /* power on */
    t->ua_asc = ASC_RESET;
}

void scsi_medium(scsi_target_t *t, const scsi_io_t *io, uint64_t bytes, bool write_protected)
{
    bool had = t->bytes != 0;
    if (io && bytes) {
        t->io = *io;
        t->bytes = bytes;
    } else {
        memset(&t->io, 0, sizeof(t->io));
        t->bytes = 0;
    }
    t->write_protected = write_protected || t->drive.type == SCSI_CDROM;
    if (t->drive.type != SCSI_DISK && (had || t->bytes)) {
        t->unit_attention = true;
        t->ua_asc = ASC_MEDIUM_CHANGED;
    }
    if (t->drive.type == SCSI_CDROM) {
        t->block = t->drive.block;
    }
    t->tape_pos = t->tape_rec_left = 0;     /* (a tape: at its beginning) */
    t->tape_mark_after = t->tape_drop_rest = false;
    t->prevent_removal = false;
}

void scsi_bus_reset(scsi_target_t *t)
{
    if (!scsi_present(t)) {
        return;
    }
    t->phase = SCSI_PHASE_FREE;
    t->data_left = 0;
    t->unit_attention = true;
    t->ua_asc = ASC_RESET;
    t->block = t->drive.block;
    t->prevent_removal = false;
}

void scsi_release(scsi_target_t *t)
{
    t->phase = SCSI_PHASE_FREE;
    t->data_left = 0;
    t->msg_len = 0;
    t->msg_then_command = false;
    t->atn = false;
}

int scsi_cdb_length(uint8_t opcode)
{
    switch (opcode >> 5) {
    case 0:
        return 6;
    case 1:
    case 2:
        return 10;
    case 5:
        return 12;
    default:
        return 0;
    }
}

void scsi_geometry(const scsi_target_t *t, uint32_t *cylinders, uint16_t *heads, uint16_t *sectors)
{
    if (t->drive.cylinders && t->drive.heads && t->drive.sectors) {
        *cylinders = t->drive.cylinders;
        *heads = t->drive.heads;
        *sectors = t->drive.sectors;
        return;
    }
    uint64_t blocks = t->bytes / 512;
    if (t->drive.type == SCSI_REMOVABLE && t->bytes == 1474560) {
        *heads = 2, *sectors = 18;
    } else if (t->drive.type == SCSI_REMOVABLE && t->bytes == 737280) {
        *heads = 2, *sectors = 9;
    } else if (t->drive.type == SCSI_REMOVABLE && t->bytes == 1228800) {
        *heads = 2, *sectors = 15;
    } else if (blocks <= (1u << 20)) {
        *heads = 8, *sectors = 32;
    } else {
        *heads = 16, *sectors = 63;
    }
    uint64_t c = blocks / (*heads * *sectors);
    *cylinders = c ? (uint32_t)c : 1;
}

/* Logical blocks of the medium in the current block size (a partial last
 * block counts: it reads with zeros after the image's end)
 */
static uint64_t blocks_of(const scsi_target_t *t)
{
    return (t->bytes + t->block - 1) / t->block;
}

/* ---- Ending a command ---- */

static scsi_phase_t check(scsi_target_t *t, uint8_t key, uint8_t asc, uint8_t ascq)
{
    t->sense_flags = 0;
    t->sense_key = key;
    t->asc = asc;
    t->ascq = ascq;
    t->sense_valid = false;
    t->sense_info = 0;
    t->status = SCSI_CHECK_CONDITION;
    t->data_left = 0;
    t->phase = SCSI_PHASE_STATUS;
    return t->phase;
}

static scsi_phase_t check_info(scsi_target_t *t, uint8_t key, uint8_t asc, uint32_t info)
{
    check(t, key, asc, 0);
    t->sense_valid = true;
    t->sense_info = info;
    return t->phase;
}

static scsi_phase_t good(scsi_target_t *t)
{
    t->status = SCSI_GOOD;
    t->data_left = 0;
    t->phase = SCSI_PHASE_STATUS;
    return t->phase;
}

/* A reply of `len` bytes built in buf, cut to the allocation length */
static scsi_phase_t reply(scsi_target_t *t, uint32_t len, uint32_t alloc)
{
    t->status = SCSI_GOOD;
    t->data_image = false;
    t->data_len = t->data_left = len < alloc ? len : alloc;
    t->phase = t->data_left ? SCSI_PHASE_DATA_IN : SCSI_PHASE_STATUS;
    return t->phase;
}

/* A parameter list of `len` bytes to come into buf (more than buf holds:
 * taken and dropped past its end)
 */
static scsi_phase_t expect(scsi_target_t *t, uint32_t len)
{
    t->status = SCSI_GOOD;
    t->data_image = false;
    t->data_len = t->data_left = len;
    memset(t->buf, 0, sizeof(t->buf));
    t->phase = len ? SCSI_PHASE_DATA_OUT : SCSI_PHASE_STATUS;
    return t->phase;
}

/* Time on the drive: the command's overhead and the transfer at the
 * drive's rate (a disk of the time ~2.5 MB/s, a 2x CD-ROM 300 KB/s, a
 * floppy 62.5 KB/s)
 */
static uint32_t busy_for(const scsi_target_t *t, uint64_t bytes)
{
    switch (t->drive.type) {
    case SCSI_CDROM:
        return 2000 + (uint32_t)(bytes * 10 / 3);
    case SCSI_REMOVABLE:
        return 3000 + (uint32_t)(bytes * 16);
    default:
        return 1000 + (uint32_t)(bytes * 2 / 5);
    }
}

/* ---- Commands ---- */

static scsi_phase_t do_inquiry(scsi_target_t *t, const uint8_t *cdb)
{
    uint8_t *b = t->buf;
    uint32_t alloc = cdb[4];
    memset(b, 0, 96);
    if (t->lun != 0) {
        b[0] = 0x7F;                    /* qualifier 3: no device at this LUN */
        b[2] = t->drive.ansi;
        b[3] = t->drive.ansi >= 2 ? 2 : 1;
        b[4] = 31;
        return reply(t, 36, alloc);
    }
    uint8_t type = t->drive.type == SCSI_CDROM ? 0x05 : t->drive.type == SCSI_TAPE ? 0x01 : 0x00;
    if (cdb[1] & 1) {                   /* vital product data */
        b[0] = type;
        b[1] = cdb[2];
        if (cdb[2] == 0x00) {           /* the pages there are */
            b[3] = 2;
            b[4] = 0x00;
            b[5] = 0x80;
            return reply(t, 6, alloc);
        }
        if (cdb[2] == 0x80) {           /* unit serial number */
            b[3] = 8;
            pad(b + 4, "00000001", 8);
            return reply(t, 12, alloc);
        }
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
    }
    if (cdb[2] != 0) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
    }
    b[0] = type;
    b[1] = t->drive.type == SCSI_DISK ? 0x00 : 0x80;   /* RMB */
    b[2] = t->drive.ansi;
    b[3] = t->drive.ansi >= 2 ? 2 : 1;                  /* response data format */
    b[4] = 31;
    pad(b + 8, t->drive.vendor, 8);
    pad(b + 16, t->drive.product, 16);
    pad(b + 32, t->drive.revision, 4);
    return reply(t, 36, alloc);
}

static scsi_phase_t do_request_sense(scsi_target_t *t, const uint8_t *cdb)
{
    uint8_t *b = t->buf;
    memset(b, 0, 18);
    if (t->lun != 0) {
        b[2] = SCSI_SENSE_ILLEGAL_REQUEST;
        b[12] = ASC_LUN_NOT_SUPPORTED;
    } else if (t->unit_attention) {
        t->unit_attention = false;
        b[2] = SCSI_SENSE_UNIT_ATTENTION;
        b[12] = t->ua_asc;
    } else {
        b[2] = t->sense_key | t->sense_flags;
        b[12] = t->asc;
        b[13] = t->ascq;
        if (t->sense_valid) {
            b[0] = 0x80;
            put32(b + 3, t->sense_info);
        }
    }
    b[0] |= 0x70;                       /* current errors */
    b[7] = 10;                          /* additional sense length */
    if (t->drive.type == SCSI_TAPE) {
        /* Bytes 8-9: the QIC-02 status bytes, as Archive's SCSI QIC drives
         * (the A3070's Viper) give them there. Amix's ct driver leaves a
         * rewind's end state only when it sees BOM at its next open, and
         * opens for writing only without WRP.
         */
        uint8_t key = b[2] & 0x0F;
        uint8_t s0 = 0, s1 = 0;
        if (t->bytes == 0) {
            s0 |= 0x40;                 /* CNI: no cartridge */
        } else {
            s0 |= 0x10;                 /* WRP: never written */
            if (t->tape_pos == 0 && t->tape_rec_left == 0) {
                s1 |= 0x08;             /* BOM */
            }
        }
        if (b[2] & 0x80) {
            s0 |= 0x01;                 /* FIL: a filemark read */
        }
        if (key == SCSI_SENSE_BLANK_CHECK) {
            s0 |= 0x08;                 /* EOM */
            s1 |= 0x20 | 0x02;          /* NDT, ERM: past the recorded data */
        }
        if (key == SCSI_SENSE_UNIT_ATTENTION) {
            s1 |= 0x01;                 /* POR */
        }
        b[8] = s0 ? (uint8_t)(s0 | 0x80) : 0;
        b[9] = s1 ? (uint8_t)(s1 | 0x80) : 0;
    }
    t->sense_key = SCSI_SENSE_NONE;
    t->asc = t->ascq = 0;
    t->sense_valid = false;
    t->sense_flags = 0;
    uint32_t alloc = cdb[4] ? cdb[4] : 4;   /* 0: four bytes (§8.2.14) */
    return reply(t, 18, alloc);
}

/* One mode page at p for page code `page` (current or default values;
 * changeable: only the header, nothing can change); its length, 0 if the
 * device hasn't the page
 */
static int mode_page(const scsi_target_t *t, uint8_t *p, int page, bool changeable)
{
    uint32_t cyl;
    uint16_t heads, sectors;
    scsi_geometry(t, &cyl, &heads, &sectors);
    bool disk = t->drive.type != SCSI_CDROM;
    int len;
    switch (page) {
    case 0x01:                          /* read-write error recovery */
        len = 12;
        break;
    case 0x02:                          /* disconnect-reconnect */
        len = 16;
        break;
    case 0x03:                          /* format device */
        if (!disk) {
            return 0;
        }
        len = 24;
        break;
    case 0x04:                          /* rigid disk geometry */
        if (!disk) {
            return 0;
        }
        len = 24;
        break;
    case 0x05:                          /* flexible disk */
        if (t->drive.type != SCSI_REMOVABLE) {
            return 0;
        }
        len = 32;
        break;
    case 0x08:                          /* caching */
        len = 12;
        break;
    case 0x0A:                          /* control mode */
        len = 8;
        break;
    case 0x0D:                          /* CD-ROM parameters */
        if (disk) {
            return 0;
        }
        len = 8;
        break;
    case 0x0E:                          /* CD-ROM audio control */
        if (disk) {
            return 0;
        }
        len = 16;
        break;
    default:
        return 0;
    }
    memset(p, 0, (size_t)len);
    p[0] = (uint8_t)page;
    p[1] = (uint8_t)(len - 2);
    if (changeable) {
        return len;
    }
    switch (page) {
    case 0x03:
        put16(p + 2, heads);            /* tracks per zone */
        put16(p + 10, sectors);
        put16(p + 12, 512);             /* bytes per physical sector */
        put16(p + 14, 1);               /* interleave */
        p[20] = (uint8_t)(0x40 | (t->drive.type == SCSI_REMOVABLE ? 0x20 : 0));  /* HSEC, RMB */
        break;
    case 0x04:
        put24(p + 2, cyl);
        p[5] = (uint8_t)heads;
        put24(p + 6, cyl);              /* write precompensation from */
        put24(p + 9, cyl);              /* reduced write current from */
        put24(p + 14, cyl);             /* landing zone */
        put16(p + 20, t->drive.rpm ? t->drive.rpm : 3600);
        break;
    case 0x05:
        put16(p + 2, t->bytes > 737280 ? 500 : 250);    /* kbit/s */
        p[4] = (uint8_t)heads;
        p[5] = (uint8_t)sectors;
        put16(p + 6, 512);
        put16(p + 8, (uint16_t)cyl);
        put16(p + 28, 300);             /* rpm */
        break;
    case 0x0D:
        put16(p + 4, 60);               /* S units per M */
        put16(p + 6, 75);               /* F units per S */
        break;
    case 0x0E:
        p[2] = 0x04;                    /* IMMED */
        p[8] = 0x01;                    /* port 0: channel 0, full volume */
        p[9] = 0xFF;
        p[10] = 0x02;                   /* port 1: channel 1 */
        p[11] = 0xFF;
        break;
    default:
        break;
    }
    return len;
}

static const uint8_t s_pages[] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x08, 0x0A, 0x0D, 0x0E };

static scsi_phase_t do_mode_sense(scsi_target_t *t, const uint8_t *cdb, bool ten)
{
    bool dbd = cdb[1] & 0x08;
    int pc = cdb[2] >> 6, page = cdb[2] & 0x3F;
    uint32_t alloc = ten ? get16(cdb + 7) : cdb[4];
    uint8_t *b = t->buf;
    int hdr = ten ? 8 : 4;
    memset(b, 0, sizeof(t->buf));
    int n = hdr;
    if (!dbd) {                         /* the block descriptor */
        uint8_t *d = b + n;
        uint64_t blocks = blocks_of(t);
        if (pc != 1) {
            put24(d + 1, blocks > 0xFFFFFF ? 0xFFFFFF : (uint32_t)blocks);
            put24(d + 5, t->block);
        } else if (t->drive.type == SCSI_CDROM) {
            put24(d + 5, 0xFFFFFF);     /* its block length can change */
        }
        n += 8;
    }
    if (page == 0x3F) {
        for (size_t i = 0; i < sizeof(s_pages); i++) {
            n += mode_page(t, b + n, s_pages[i], pc == 1);
        }
    } else if (page != 0) {
        int len = mode_page(t, b + n, page, pc == 1);
        if (len == 0) {
            return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
        }
        n += len;
    }
    uint8_t specific = t->write_protected && t->drive.type != SCSI_CDROM ? 0x80 : 0x00;
    if (ten) {
        put16(b, (uint32_t)(n - 2));
        b[3] = specific;
        b[7] = dbd ? 0 : 8;
    } else {
        b[0] = (uint8_t)(n - 1);
        b[2] = specific;
        b[3] = dbd ? 0 : 8;
    }
    return reply(t, (uint32_t)n, alloc);
}

/* MODE SELECT's parameter list has come: the block descriptor's length
 * (512 or 2048 on a CD-ROM; a disk keeps 512); pages taken as they are
 */
static void mode_select_done(scsi_target_t *t, bool ten)
{
    const uint8_t *b = t->buf;
    uint32_t got = t->data_len < sizeof(t->buf) ? t->data_len : sizeof(t->buf);
    uint32_t hdr = ten ? 8 : 4;
    if (got < hdr) {
        return;
    }
    uint32_t bdl = ten ? get16(b + 6) : b[3];
    if (bdl >= 8 && got >= hdr + 8) {
        uint32_t len = get24(b + hdr + 5);
        if (t->drive.type == SCSI_TAPE && len == 0) {
            t->block = 0;               /* (a tape: variable-length records) */
            return;
        }
        if (len == 0 || len == t->block) {
            return;
        }
        if (t->drive.type == SCSI_CDROM && (len == 512 || len == 2048)) {
            t->block = len;
        } else if (t->drive.type == SCSI_TAPE && len == 512) {
            t->block = len;
        } else {
            check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_PARAM, 0);
        }
    }
}

static scsi_phase_t do_read_toc(scsi_target_t *t, const uint8_t *cdb)
{
    bool msf = cdb[1] & 0x02;
    uint8_t start = cdb[6];
    uint32_t alloc = get16(cdb + 7);
    if (start > 1 && start != 0xAA) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
    }
    uint8_t *b = t->buf;
    memset(b, 0, 32);
    int n = 4;
    b[2] = 1;                           /* first and last track */
    b[3] = 1;
    uint32_t frames = (uint32_t)((t->bytes + 2047) / 2048);
    for (int i = 0; i < 2; i++) {
        uint8_t track = i == 0 ? 1 : 0xAA;
        if (i == 0 && start == 0xAA) {
            continue;
        }
        uint8_t *d = b + n;
        d[1] = 0x14;                    /* ADR 1, data track */
        d[2] = track;
        uint32_t lba = i == 0 ? 0 : (uint32_t)blocks_of(t);
        if (msf) {
            uint32_t f = (i == 0 ? 0 : frames) + 150;
            d[5] = (uint8_t)(f / (75 * 60));
            d[6] = (uint8_t)(f / 75 % 60);
            d[7] = (uint8_t)(f % 75);
        } else {
            put32(d + 4, lba);
        }
        n += 8;
    }
    put16(b, (uint32_t)(n - 2));
    return reply(t, (uint32_t)n, alloc);
}

static scsi_phase_t do_read_subchannel(scsi_target_t *t, const uint8_t *cdb)
{
    uint32_t alloc = get16(cdb + 7);
    uint8_t *b = t->buf;
    memset(b, 0, 16);
    b[1] = 0x15;                        /* no current audio status */
    if (!(cdb[2] & 0x40)) {             /* SubQ off: the header alone */
        return reply(t, 4, alloc);
    }
    if (cdb[3] != 0x01) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
    }
    put16(b + 2, 12);
    b[4] = 0x01;                        /* current position */
    b[5] = 0x14;
    b[6] = 1;                           /* track 1, index 1 */
    b[7] = 1;
    return reply(t, 16, alloc);
}

/* READ and WRITE (6, 10) and VERIFY's data */
static scsi_phase_t transfer(scsi_target_t *t, uint32_t lba, uint32_t count, bool write)
{
    if (t->bytes == 0) {
        return check(t, SCSI_SENSE_NOT_READY, ASC_NO_MEDIUM, 0);
    }
    if (write && t->drive.type == SCSI_CDROM) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_OPCODE, 0);
    }
    if ((uint64_t)lba + count > blocks_of(t)) {
        return check_info(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, lba);
    }
    if (write && t->write_protected) {
        return check(t, SCSI_SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
    }
    t->status = SCSI_GOOD;
    t->data_image = true;
    t->data_offset = (uint64_t)lba * t->block;
    t->data_len = t->data_left = count * t->block;
    t->busy_us = busy_for(t, t->data_len);
    if (count == 0) {
        return good(t);
    }
    t->phase = write ? SCSI_PHASE_DATA_OUT : SCSI_PHASE_DATA_IN;
    if (write) {
        t->writes++;
    } else {
        t->reads++;
    }
    return t->phase;
}

static bool needs_medium(uint8_t op)
{
    switch (op) {
    case 0x00:                          /* TEST UNIT READY */
    case 0x01:                          /* REZERO UNIT */
    case 0x04:                          /* FORMAT UNIT */
    case 0x0B:                          /* SEEK */
    case 0x25:                          /* READ CAPACITY */
    case 0x2B:
    case 0x2F:                          /* VERIFY */
    case 0x42:                          /* READ SUB-CHANNEL */
    case 0x43:                          /* READ TOC */
    case 0x44:                          /* READ HEADER */
        return true;
    default:
        return false;
    }
}


/* ---- A tape (SCSI_TAPE): a SIMH .tap image ----
 *
 * Records: a 32-bit little-endian length, the bytes (padded to an even
 * count), the length again; a length of 0 is a filemark, all ones (or the
 * image's end) the end of the recorded data. A fixed-block READ (the QIC
 * drives' 512 bytes) takes the records up to the next filemark as one
 * stream; a variable one returns a record. Never written: a write is
 * DATA PROTECT.
 */
#define TAPE_EOD    0xFFFFFFFFu

/* The length at `at` (TAPE_EOD past the image's end or on an error) */
static uint32_t tape_word(scsi_target_t *t, uint64_t at)
{
    uint8_t b[4];
    if (at + 4 > t->bytes || !t->io.read(t->io.ctx, at, b, 4)) {
        return TAPE_EOD;
    }
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static bool tape_end(uint32_t len)
{
    return len == TAPE_EOD || (len & 0x80000000u);
}

/* The header at tape_pos opens its record: its length, 0 a filemark
 * (passed), TAPE_EOD the end (stays there)
 */
static uint32_t tape_open(scsi_target_t *t)
{
    uint32_t len = tape_word(t, t->tape_pos);
    if (tape_end(len)) {
        return TAPE_EOD;
    }
    if (len == 0) {
        t->tape_pos += 4;
        return 0;
    }
    t->tape_rec_data = t->tape_pos + 4;
    t->tape_rec_left = len;
    t->tape_rec_next = t->tape_pos + 4 + len + (len & 1) + 4;
    t->tape_pos = t->tape_rec_next;
    return len;
}

/* Bytes the stream holds from here before the next filemark or the end,
 * up to `want`; *stop: 0 enough, 1 a filemark, 2 the end. Moves nothing.
 */
static uint32_t tape_ahead(scsi_target_t *t, uint32_t want, int *stop)
{
    uint32_t have = t->tape_rec_left;
    uint64_t at = t->tape_rec_left ? t->tape_rec_next : t->tape_pos;
    *stop = 0;
    while (have < want) {
        uint32_t len = tape_word(t, at);
        if (tape_end(len)) {
            *stop = 2;
            break;
        }
        if (len == 0) {
            *stop = 1;
            break;
        }
        have += len;
        at += 4 + len + (len & 1) + 4;
    }
    return have < want ? have : want;
}

/* n bytes of the stream (tape_ahead() said they're there) into dst */
static bool tape_stream(scsi_target_t *t, uint8_t *dst, uint32_t n)
{
    while (n) {
        if (t->tape_rec_left == 0) {
            uint32_t len = tape_open(t);
            if (len == 0 || len == TAPE_EOD) {
                return false;           /* (a mark or the end: not where tape_ahead() said) */
            }
        }
        uint32_t k = n < t->tape_rec_left ? n : t->tape_rec_left;
        if (!t->io.read(t->io.ctx, t->tape_rec_data, dst, k)) {
            return false;
        }
        t->tape_rec_data += k;
        t->tape_rec_left -= k;
        dst += k;
        n -= k;
    }
    return true;
}

/* The command ends CHECK CONDITION with sense key `key`, byte 2's flags
 * and the residue (information), after the data phase if there is one
 */
static scsi_phase_t tape_status(scsi_target_t *t, uint32_t data, uint8_t key, uint8_t flags, uint8_t ascq,
                                uint32_t residue)
{
    t->sense_key = key;
    t->sense_flags = flags;
    t->asc = 0;
    t->ascq = ascq;
    t->sense_valid = true;
    t->sense_info = residue;
    t->status = SCSI_CHECK_CONDITION;
    t->data_image = false;
    t->data_len = t->data_left = data;
    t->phase = data ? SCSI_PHASE_DATA_IN : SCSI_PHASE_STATUS;
    return t->phase;
}

static scsi_phase_t tape_read(scsi_target_t *t, const uint8_t *cdb)
{
    bool fixed = cdb[1] & 1, sili = cdb[1] & 2;
    uint32_t count = get24(cdb + 2);
    t->tape_mark_after = t->tape_drop_rest = false;
    t->data_image = false;
    if (count == 0) {
        return good(t);
    }
    if (fixed) {
        if (t->block == 0) {
            return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
        }
        uint32_t want = count * t->block;
        int stop;
        uint32_t have = tape_ahead(t, want, &stop);
        uint32_t blocks = have / t->block, data = blocks * t->block;
        t->reads++;
        t->busy_us = busy_for(t, data);
        if (stop == 0) {
            t->status = SCSI_GOOD;
            t->data_len = t->data_left = data;
            t->phase = SCSI_PHASE_DATA_IN;
            return t->phase;
        }
        if (stop == 1) {
            if (data == 0) {                    /* at the mark: past it now */
                t->tape_rec_left = 0;
                t->tape_pos += 4;
            } else {
                t->tape_mark_after = true;      /* (past it once the blocks are read) */
            }
            return tape_status(t, data, SCSI_SENSE_NONE, 0x80, ASCQ_FILEMARK, count - blocks);
        }
        return tape_status(t, data, SCSI_SENSE_BLANK_CHECK, 0x40, ASCQ_END_OF_DATA, count - blocks);
    }
    /* variable: a record */
    if (t->tape_rec_left == 0) {
        uint32_t len = tape_open(t);
        if (len == 0) {
            return tape_status(t, 0, SCSI_SENSE_NONE, 0x80, ASCQ_FILEMARK, count);
        }
        if (len == TAPE_EOD) {
            return tape_status(t, 0, SCSI_SENSE_BLANK_CHECK, 0x40, ASCQ_END_OF_DATA, count);
        }
    }
    uint32_t len = t->tape_rec_left;
    uint32_t data = len < count ? len : count;
    t->tape_drop_rest = true;
    t->reads++;
    t->busy_us = busy_for(t, data);
    if (len != count && !sili) {
        return tape_status(t, data, SCSI_SENSE_NONE, 0x20, 0, count - len);   /* ILI: the residue */
    }
    t->status = SCSI_GOOD;
    t->data_len = t->data_left = data;
    t->phase = SCSI_PHASE_DATA_IN;
    return t->phase;
}

/* SPACE: blocks (records), filemarks or to the end of the data */
static scsi_phase_t tape_space(scsi_target_t *t, const uint8_t *cdb)
{
    int code = cdb[1] & 7;
    int32_t count = (int32_t)(get24(cdb + 2) << 8) >> 8;
    if (t->tape_rec_left) {                     /* (past the record being read) */
        t->tape_rec_left = 0;
        t->tape_pos = t->tape_rec_next;
    }
    if (code == 3) {                            /* to the end of the data */
        for (;;) {
            uint32_t len = tape_word(t, t->tape_pos);
            if (tape_end(len)) {
                return good(t);
            }
            t->tape_pos += len ? 4 + len + (len & 1) + 4 : 4;
        }
    }
    if (code != 0 && code != 1) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_CDB, 0);
    }
    bool marks = code == 1;
    while (count > 0) {
        uint32_t len = tape_word(t, t->tape_pos);
        if (tape_end(len)) {
            return tape_status(t, 0, SCSI_SENSE_BLANK_CHECK, 0x40, ASCQ_END_OF_DATA, (uint32_t)count);
        }
        if (len == 0) {
            t->tape_pos += 4;
            if (!marks) {                       /* blocks: a filemark stops them, crossed */
                return tape_status(t, 0, SCSI_SENSE_NONE, 0x80, ASCQ_FILEMARK, (uint32_t)count);
            }
            count--;
            continue;
        }
        t->tape_pos += 4 + len + (len & 1) + 4;
        if (!marks) {
            /* (a record of the block's size, or that many blocks of a longer one) */
            uint32_t n = t->block ? (len + t->block - 1) / t->block : 1;
            count -= (int32_t)(n < (uint32_t)count ? n : (uint32_t)count);
        }
    }
    while (count < 0) {
        if (t->tape_pos == 0) {                 /* the beginning */
            return tape_status(t, 0, SCSI_SENSE_NONE, 0x40, ASCQ_BEGINNING, (uint32_t)-count);
        }
        uint32_t len = tape_word(t, t->tape_pos - 4);
        if (len == TAPE_EOD) {
            return check(t, SCSI_SENSE_MEDIUM_ERROR, ASC_READ_ERROR, 0);
        }
        if (len == 0) {                         /* a filemark: before it (its BOT side) */
            t->tape_pos -= 4;
            if (!marks) {
                return tape_status(t, 0, SCSI_SENSE_NONE, 0x80, ASCQ_FILEMARK, (uint32_t)-count);
            }
            count++;
            continue;
        }
        t->tape_pos -= 4 + len + (len & 1) + 4;
        if (!marks) {
            count++;
        }
    }
    return good(t);
}

/* MODE SENSE on a tape: the header and a block descriptor (QIC-150's
 * density, the block size: 0 variable); buffered, write protected
 */
static scsi_phase_t tape_mode_sense(scsi_target_t *t, const uint8_t *cdb, bool ten)
{
    uint32_t alloc = ten ? get16(cdb + 7) : cdb[4];
    bool dbd = cdb[1] & 0x08;
    uint8_t *b = t->buf;
    memset(b, 0, 32);
    int hdr = ten ? 8 : 4, n = hdr;
    if (!dbd) {
        b[n] = 0x10;                            /* density: QIC-150 */
        put24(b + n + 5, t->block);
        n += 8;
    }
    uint8_t specific = 0x80 | 0x10;             /* write protected, buffered */
    if (ten) {
        put16(b, (uint32_t)(n - 2));
        b[3] = specific;
        b[7] = dbd ? 0 : 8;
    } else {
        b[0] = (uint8_t)(n - 1);
        b[2] = specific;
        b[3] = dbd ? 0 : 8;
    }
    return reply(t, (uint32_t)n, alloc);
}

static scsi_phase_t tape_command(scsi_target_t *t, const uint8_t *cdb)
{
    uint8_t op = cdb[0];
    switch (op) {
    case 0x05:                                  /* READ BLOCK LIMITS: 512 bytes, fixed */
        memset(t->buf, 0, 6);
        put24(t->buf + 1, 512);
        put16(t->buf + 4, 512);
        return reply(t, 6, 6);
    case 0x15:                                  /* MODE SELECT (6) */
        return expect(t, cdb[4]);
    case 0x55:                                  /* MODE SELECT (10) */
        return expect(t, get16(cdb + 7));
    case 0x1A:                                  /* MODE SENSE (6) */
        return tape_mode_sense(t, cdb, false);
    case 0x5A:                                  /* MODE SENSE (10) */
        return tape_mode_sense(t, cdb, true);
    case 0x16:                                  /* RESERVE UNIT */
    case 0x17:                                  /* RELEASE UNIT */
        return good(t);
    case 0x1E:                                  /* PREVENT ALLOW MEDIUM REMOVAL */
        t->prevent_removal = cdb[4] & 1;
        return good(t);
    default:
        break;
    }
    if (t->bytes == 0) {
        return check(t, SCSI_SENSE_NOT_READY, ASC_NO_MEDIUM, 0);
    }
    switch (op) {
    case 0x00:                                  /* TEST UNIT READY */
        return good(t);
    case 0x01:                                  /* REWIND */
    case 0x1B:                                  /* LOAD UNLOAD: both to the beginning */
        t->tape_pos = t->tape_rec_left = 0;
        t->tape_mark_after = t->tape_drop_rest = false;
        return good(t);
    case 0x08:                                  /* READ (6) */
        return tape_read(t, cdb);
    case 0x11:                                  /* SPACE */
        return tape_space(t, cdb);
    case 0x13:                                  /* VERIFY (6): nothing compared */
        return good(t);
    case 0x34:                                  /* READ POSITION: at the beginning or not */
        memset(t->buf, 0, 20);
        t->buf[0] = (t->tape_pos == 0 && t->tape_rec_left == 0) ? 0x80 : 0x00;
        return reply(t, 20, 20);
    case 0x0A:                                  /* WRITE (6) */
    case 0x10:                                  /* WRITE FILEMARKS */
    case 0x19:                                  /* ERASE */
        return check(t, SCSI_SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
    default:
        break;
    }
    return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_OPCODE, 0);
}

scsi_phase_t scsi_command(scsi_target_t *t, const uint8_t *cdb, int len)
{
    if (len > (int)sizeof(t->cdb)) {
        len = sizeof(t->cdb);
    }
    memcpy(t->cdb, cdb, (size_t)len);
    t->cdb_len = len;
    t->data_left = 0;
    t->busy_us = busy_for(t, 0);
    t->msg_then_command = false;
    uint8_t op = cdb[0];
    if (!t->atn_identified) {           /* SCSI-1: the LUN in the CDB */
        t->lun = cdb[1] >> 5;
    }
    if (scsi_cdb_length(op) == 0 || len < scsi_cdb_length(op)) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_OPCODE, 0);
    }
    if (op == 0x12) {
        return do_inquiry(t, cdb);
    }
    if (op == 0x03) {
        return do_request_sense(t, cdb);
    }
    if (t->lun != 0) {
        return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_LUN_NOT_SUPPORTED, 0);
    }
    if (t->unit_attention) {
        t->unit_attention = false;
        return check(t, SCSI_SENSE_UNIT_ATTENTION, t->ua_asc, 0);
    }
    if (t->drive.type == SCSI_TAPE) {
        return tape_command(t, cdb);
    }
    if (needs_medium(op) && t->bytes == 0) {
        return check(t, SCSI_SENSE_NOT_READY, ASC_NO_MEDIUM, 0);
    }
    bool cd = t->drive.type == SCSI_CDROM;
    switch (op) {
    case 0x00:                          /* TEST UNIT READY */
    case 0x01:                          /* REZERO UNIT */
    case 0x0B:                          /* SEEK (6) */
    case 0x2B:                          /* SEEK (10) */
    case 0x16:                          /* RESERVE */
    case 0x17:                          /* RELEASE */
    case 0x1B:                          /* START STOP UNIT (the medium stays: the runtime's drive has it) */
    case 0x35:                          /* SYNCHRONIZE CACHE */
        return good(t);
    case 0x1E:                          /* PREVENT ALLOW MEDIUM REMOVAL */
        t->prevent_removal = cdb[4] & 1;
        return good(t);
    case 0x04:                          /* FORMAT UNIT: a defect list if FMTDATA; the data stays */
        if (cd) {
            break;
        }
        if (t->write_protected) {
            return check(t, SCSI_SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0);
        }
        t->busy_us = busy_for(t, 0) + 100000;
        return expect(t, (cdb[1] & 0x10) ? 4 : 0);   /* the header; its list's length then */
    case 0x07:                          /* REASSIGN BLOCKS: the defect list */
        if (cd) {
            break;
        }
        return expect(t, 4);
    case 0x08:                          /* READ (6) */
    case 0x0A: {                        /* WRITE (6) */
        uint32_t lba = (uint32_t)(cdb[1] & 0x1F) << 16 | get16(cdb + 2);
        return transfer(t, lba, cdb[4] ? cdb[4] : 256, op == 0x0A);
    }
    case 0x28:                          /* READ (10) */
    case 0x2A:                          /* WRITE (10) */
    case 0x2E:                          /* WRITE AND VERIFY (10) */
        return transfer(t, get32(cdb + 2), get16(cdb + 7), op != 0x28);
    case 0x2F:                          /* VERIFY (10): BytChk's data taken, not compared */
        if (cdb[1] & 0x02) {
            uint32_t count = get16(cdb + 7);
            if ((uint64_t)get32(cdb + 2) + count > blocks_of(t)) {
                return check_info(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, get32(cdb + 2));
            }
            return expect(t, count * t->block);
        }
        return good(t);
    case 0x15:                          /* MODE SELECT (6) */
        return expect(t, cdb[4]);
    case 0x55:                          /* MODE SELECT (10) */
        return expect(t, get16(cdb + 7));
    case 0x1A:                          /* MODE SENSE (6) */
        return do_mode_sense(t, cdb, false);
    case 0x5A:                          /* MODE SENSE (10) */
        return do_mode_sense(t, cdb, true);
    case 0x1C:                          /* RECEIVE DIAGNOSTIC RESULTS */
        memset(t->buf, 0, 4);
        return reply(t, 4, get16(cdb + 3));
    case 0x1D:                          /* SEND DIAGNOSTIC: the self-test passes */
        return expect(t, get16(cdb + 3));
    case 0x25: {                        /* READ CAPACITY */
        uint64_t blocks = blocks_of(t);
        put32(t->buf, (uint32_t)(blocks - 1));
        put32(t->buf + 4, t->block);
        return reply(t, 8, 8);
    }
    case 0x37:                          /* READ DEFECT DATA (10): none */
        if (cd) {
            break;
        }
        memset(t->buf, 0, 4);
        t->buf[1] = cdb[2] & 0x1F;
        return reply(t, 4, get16(cdb + 7));
    case 0x42:                          /* READ SUB-CHANNEL */
        if (!cd) {
            break;
        }
        return do_read_subchannel(t, cdb);
    case 0x43:                          /* READ TOC */
        if (!cd) {
            break;
        }
        return do_read_toc(t, cdb);
    case 0x44: {                        /* READ HEADER: mode 1 */
        if (!cd) {
            break;
        }
        uint32_t lba = get32(cdb + 2);
        if (lba >= blocks_of(t)) {
            return check_info(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, lba);
        }
        memset(t->buf, 0, 8);
        t->buf[0] = 1;
        put32(t->buf + 4, lba);
        return reply(t, 8, get16(cdb + 7));
    }
    default:
        break;
    }
    return check(t, SCSI_SENSE_ILLEGAL_REQUEST, ASC_INVALID_OPCODE, 0);
}

/* ---- The data phase ---- */

uint32_t scsi_data_in(scsi_target_t *t, uint8_t *dst, uint32_t max)
{
    if (t->phase != SCSI_PHASE_DATA_IN) {
        return 0;
    }
    uint32_t n = max < t->data_left ? max : t->data_left;
    if (t->drive.type == SCSI_TAPE && t->cdb[0] == 0x08) {
        if (!tape_stream(t, dst, n)) {
            check(t, SCSI_SENSE_MEDIUM_ERROR, ASC_READ_ERROR, 0);
            return 0;
        }
        t->data_left -= n;
        if (t->data_left == 0) {
            if (t->tape_mark_after) {           /* the filemark the blocks stopped at: past it */
                t->tape_mark_after = false;
                t->tape_rec_left = 0;
                t->tape_pos += 4;
            }
            if (t->tape_drop_rest && t->tape_rec_left) {    /* the record's rest */
                t->tape_rec_left = 0;
                t->tape_pos = t->tape_rec_next;
            }
            t->tape_drop_rest = false;
            t->phase = SCSI_PHASE_STATUS;
        }
        return n;
    }
    if (t->data_image) {
        /* After the image's end (a partial last block): zeros */
        uint64_t end = t->data_offset + n;
        uint32_t from_image = end <= t->bytes ? n : t->data_offset < t->bytes ? (uint32_t)(t->bytes - t->data_offset) : 0;
        if (from_image && !t->io.read(t->io.ctx, t->data_offset, dst, from_image)) {
            check_info(t, SCSI_SENSE_MEDIUM_ERROR, ASC_READ_ERROR, (uint32_t)(t->data_offset / t->block));
            return 0;
        }
        memset(dst + from_image, 0, n - from_image);
        t->data_offset += n;
    } else {
        memcpy(dst, t->buf + (t->data_len - t->data_left), n);
    }
    t->data_left -= n;
    if (t->data_left == 0) {
        t->phase = SCSI_PHASE_STATUS;
    }
    return n;
}

/* A parameter list complete: what its command does with it */
static void params_done(scsi_target_t *t)
{
    switch (t->cdb[0]) {
    case 0x15:
        mode_select_done(t, false);
        break;
    case 0x55:
        mode_select_done(t, true);
        break;
    case 0x04:                          /* FORMAT UNIT's header: then its defect list */
    case 0x07: {                        /* REASSIGN BLOCKS' header: then its list */
        uint32_t list = get16(t->buf + 2);
        if (t->data_len == 4 && list) {
            t->data_len = 4 + list;
            t->data_left = list;
            t->phase = SCSI_PHASE_DATA_OUT;
            return;
        }
        break;
    }
    default:
        break;
    }
}

uint32_t scsi_data_out(scsi_target_t *t, const uint8_t *src, uint32_t n)
{
    if (t->phase != SCSI_PHASE_DATA_OUT) {
        return 0;
    }
    if (n > t->data_left) {
        n = t->data_left;
    }
    if (t->data_image) {
        if (!t->io.write(t->io.ctx, t->data_offset, src, n)) {
            check_info(t, SCSI_SENSE_MEDIUM_ERROR, ASC_WRITE_ERROR, (uint32_t)(t->data_offset / t->block));
            return 0;
        }
        t->data_offset += n;
        if (t->data_offset > t->bytes) {
            t->bytes = t->data_offset;      /* a partial last block filled */
        }
    } else {
        uint32_t at = t->data_len - t->data_left;
        if (at < sizeof(t->buf)) {
            uint32_t k = n < sizeof(t->buf) - at ? n : (uint32_t)sizeof(t->buf) - at;
            memcpy(t->buf + at, src, k);
        }
    }
    t->data_left -= n;
    if (t->data_left == 0) {
        t->phase = SCSI_PHASE_STATUS;
        if (!t->data_image) {
            params_done(t);
        }
    }
    return n;
}

/* ---- Messages and status ---- */

bool scsi_select(scsi_target_t *t, bool atn)
{
    if (!scsi_present(t)) {
        return false;
    }
    t->lun = 0;
    t->atn_identified = false;
    t->msg_len = 0;
    t->msg_then_command = false;
    t->data_left = 0;
    t->cdb_len = 0;
    t->atn = false;
    t->phase = atn ? SCSI_PHASE_MSG_OUT : SCSI_PHASE_COMMAND;
    return true;
}

void scsi_message_out(scsi_target_t *t, uint8_t m)
{
    if (t->msg_len > 0) {               /* the rest of a longer message */
        t->msg_buf[t->msg_len++] = m;
        int need = t->msg_buf[0] == 0x01 ? (t->msg_len >= 2 ? t->msg_buf[1] + 2 : 2) : 2;
        if (t->msg_len >= need || t->msg_len == (int)sizeof(t->msg_buf)) {
            bool extended = t->msg_buf[0] == 0x01;
            t->msg_len = 0;
            if (extended) {             /* SDTR, WDTR: rejected, so transfers stay asynchronous, 8 bits */
                t->message = 0x07;
                t->msg_then_command = true;
                t->phase = SCSI_PHASE_MSG_IN;
                return;
            }
            t->phase = t->atn ? SCSI_PHASE_MSG_OUT : SCSI_PHASE_COMMAND;  /* a queue tag: taken, not used */
        }
        return;
    }
    if (m & 0x80) {                     /* IDENTIFY */
        t->lun = m & 7;
        t->atn_identified = true;
        t->phase = t->atn ? SCSI_PHASE_MSG_OUT : SCSI_PHASE_COMMAND;
        return;
    }
    switch (m) {
    case 0x01:                          /* extended message */
    case 0x20:                          /* simple, head of queue, ordered queue tags */
    case 0x21:
    case 0x22:
        t->msg_buf[0] = m;
        t->msg_len = 1;
        return;
    case 0x0C:                          /* BUS DEVICE RESET */
        scsi_bus_reset(t);
        return;
    case 0x06:                          /* ABORT */
    case 0x0D:                          /* ABORT TAG */
    case 0x0E:                          /* CLEAR QUEUE */
        t->data_left = 0;
        t->phase = SCSI_PHASE_FREE;
        return;
    case 0x08:                          /* NO OPERATION */
    case 0x05:                          /* INITIATOR DETECTED ERROR */
    case 0x07:                          /* MESSAGE REJECT */
    case 0x09:                          /* MESSAGE PARITY ERROR */
        if (t->phase == SCSI_PHASE_MSG_OUT && !t->atn) {
            t->phase = SCSI_PHASE_COMMAND;
        }
        return;
    default:                            /* not supported: MESSAGE REJECT */
        t->message = 0x07;
        t->msg_then_command = true;
        t->phase = SCSI_PHASE_MSG_IN;
        return;
    }
}

void scsi_attention(scsi_target_t *t, bool asserted)
{
    t->atn = asserted;
    if (asserted && t->phase == SCSI_PHASE_COMMAND && t->cdb_len == 0) {
        t->phase = SCSI_PHASE_MSG_OUT;      /* before the command: more messages */
    } else if (!asserted && t->phase == SCSI_PHASE_MSG_OUT && t->msg_len == 0) {
        t->phase = SCSI_PHASE_COMMAND;
    }
}

uint8_t scsi_status(scsi_target_t *t)
{
    t->data_left = 0;
    t->message = 0x00;                  /* COMMAND COMPLETE */
    t->msg_then_command = false;
    t->phase = SCSI_PHASE_MSG_IN;
    return t->status;
}

uint8_t scsi_message_in(scsi_target_t *t)
{
    uint8_t m = t->message;
    t->phase = t->msg_then_command ? SCSI_PHASE_COMMAND : SCSI_PHASE_FREE;
    t->msg_then_command = false;
    t->message = 0x00;
    return m;
}

/*
 * The SCSI targets' test: an adapter's transactions against a disk, a
 * CD-ROM, a removable drive and a tape on images in memory, checked
 * against the SCSI-2 standard's replies.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "scsi.h"

static int s_checks, s_failed;

#define CHECK(cond, ...) do { s_checks++; if (!(cond)) { s_failed++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* An image in memory */
typedef struct {
    uint8_t *data;
    uint64_t size;
    bool fail;
} mem_t;

static bool mem_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    mem_t *m = ctx;
    if (m->fail || off + n > m->size) {
        return false;
    }
    memcpy(buf, m->data + off, n);
    return true;
}

static bool mem_write(void *ctx, uint64_t off, const void *buf, uint32_t n)
{
    mem_t *m = ctx;
    if (m->fail || off + n > m->size) {
        return false;
    }
    memcpy(m->data + off, buf, n);
    return true;
}

/* One transaction as an adapter runs it: selection with ATN and IDENTIFY,
 * the CDB, the data (in: into `in`, chunks of `chunk`; out: from `out`),
 * the status and COMMAND COMPLETE. Returns the status; *got the bytes in
 */
static int run(scsi_target_t *t, uint8_t lun, const uint8_t *cdb, uint8_t *in, uint32_t *got,
               const uint8_t *out, uint32_t out_len, uint32_t chunk)
{
    if (!scsi_select(t, true)) {
        return -1;
    }
    scsi_message_out(t, (uint8_t)(0x80 | lun));
    if (t->phase != SCSI_PHASE_COMMAND) {
        return -2;
    }
    scsi_phase_t p = scsi_command(t, cdb, scsi_cdb_length(cdb[0]) ? scsi_cdb_length(cdb[0]) : 6);
    uint32_t n = 0;
    while (p == SCSI_PHASE_DATA_IN) {
        uint32_t k = scsi_data_in(t, in + n, chunk);
        n += k;
        p = t->phase;
        if (k == 0) {
            break;
        }
    }
    uint32_t o = 0;
    while (p == SCSI_PHASE_DATA_OUT) {
        uint32_t want = chunk < out_len - o ? chunk : out_len - o;
        uint32_t k = scsi_data_out(t, out + o, want);
        o += k;
        p = t->phase;
        if (k == 0) {
            break;
        }
    }
    if (got) {
        *got = n;
    }
    if (t->phase != SCSI_PHASE_STATUS) {
        return -3;
    }
    int status = scsi_status(t);
    uint8_t msg = scsi_message_in(t);
    if (msg != 0 || t->phase != SCSI_PHASE_FREE) {
        return -4;
    }
    return status;
}

static uint8_t sense_key(scsi_target_t *t, uint8_t *asc)
{
    uint8_t cdb[6] = { 0x03, 0, 0, 0, 18, 0 }, b[32];
    uint32_t n;
    run(t, 0, cdb, b, &n, NULL, 0, 64);
    *asc = b[12];
    return b[2] & 0x0F;
}

static void test_disk(void)
{
    mem_t m = { calloc(1, 1 << 20), 1 << 20, false };
    scsi_target_t t;
    scsi_drive_t d = { .type = SCSI_DISK, .vendor = "QUANTUM", .product = "P105S 910-10-94x", .revision = "A.5" };
    scsi_attach(&t, &d);
    scsi_io_t io = { mem_read, mem_write, &m };
    scsi_medium(&t, &io, m.size, false);
    uint8_t b[4096], asc;
    uint32_t n;

    /* Power on: UNIT ATTENTION once, INQUIRY unaffected */
    uint8_t tur[6] = { 0 };
    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
    CHECK(run(&t, 0, inq, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 36, "inquiry %u", n);
    CHECK(b[0] == 0 && b[1] == 0 && b[2] == 2 && !memcmp(b + 8, "QUANTUM P105S 910-10-94xA.5 ", 28), "inquiry fields");
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "power-on unit attention");
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_UNIT_ATTENTION && asc == 0x29, "UA sense %x", asc);
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_GOOD, "ready after UA");

    /* REQUEST SENSE with allocation length 0: four bytes */
    uint8_t rs0[6] = { 0x03, 0, 0, 0, 0, 0 };
    CHECK(run(&t, 0, rs0, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 4, "sense alloc 0 gives %u", n);

    /* READ CAPACITY */
    uint8_t cap[10] = { 0x25 };
    CHECK(run(&t, 0, cap, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 8, "capacity");
    CHECK(b[0] == 0 && b[1] == 0 && b[2] == 0x07 && b[3] == 0xFF && b[6] == 2 && b[7] == 0, "capacity 2047 x 512");

    /* WRITE (10) in odd chunks, READ (6) back */
    uint8_t data[1024];
    for (int i = 0; i < 1024; i++) {
        data[i] = (uint8_t)(i * 7 + 3);
    }
    uint8_t wr[10] = { 0x2A, 0, 0, 0, 0, 10, 0, 0, 2, 0 };
    CHECK(run(&t, 0, wr, NULL, NULL, data, 1024, 100) == SCSI_GOOD, "write 10");
    CHECK(!memcmp(m.data + 10 * 512, data, 1024), "written at block 10");
    uint8_t rd6[6] = { 0x08, 0, 0, 10, 2, 0 };
    CHECK(run(&t, 0, rd6, b, &n, NULL, 0, 333) == SCSI_GOOD && n == 1024 && !memcmp(b, data, 1024), "read 6 back");
    CHECK(t.reads == 1 && t.writes == 1, "counters");

    /* READ (6) count 0 is 256 blocks */
    static uint8_t big[256 * 512];
    uint8_t rd256[6] = { 0x08, 0, 0, 0, 0, 0 };
    CHECK(run(&t, 0, rd256, big, &n, NULL, 0, 4096) == SCSI_GOOD && n == 256 * 512, "read 6 of 256: %u", n);

    /* Out of range: ILLEGAL REQUEST, the LBA in the information field */
    uint8_t far[10] = { 0x28, 0, 0, 0, 0x07, 0xFF, 0, 0, 2, 0 };
    CHECK(run(&t, 0, far, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "past the end");
    uint8_t rs[6] = { 0x03, 0, 0, 0, 18, 0 };
    run(&t, 0, rs, b, &n, NULL, 0, 512);
    CHECK((b[0] & 0x80) && b[2] == 5 && b[12] == 0x21 && b[5] == 0x07 && b[6] == 0xFF, "LBA out of range, info");

    /* MODE SENSE (6), pages 3 and 4: the geometry; the block descriptor */
    uint8_t ms[6] = { 0x1A, 0, 0x03, 0, 255, 0 };
    CHECK(run(&t, 0, ms, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 4 + 8 + 24, "mode sense 3: %u", n);
    CHECK(b[0] == n - 1 && b[3] == 8 && b[4 + 5] == 0 && b[4 + 6] == 2 && b[4 + 7] == 0, "header, block 512");
    CHECK(b[12] == 0x03 && b[13] == 22 && b[12 + 11] == 32 && b[12 + 3] == 8, "page 3: 8 heads, 32 sectors");
    ms[2] = 0x04;
    run(&t, 0, ms, b, &n, NULL, 0, 512);
    CHECK(b[12] == 0x04 && b[12 + 4] == 8 && b[12 + 5] == 8, "page 4: 8 cylinders, 8 heads");
    ms[2] = 0x3F;
    ms[1] = 0x08;                       /* DBD */
    CHECK(run(&t, 0, ms, b, &n, NULL, 0, 512) == SCSI_GOOD && b[3] == 0 && b[4] == 0x01, "all pages, no descriptor");
    ms[2] = 0x0D;                       /* a CD-ROM page on a disk */
    CHECK(run(&t, 0, ms, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "page 0D refused on a disk");
    sense_key(&t, &asc);
    CHECK(asc == 0x24, "invalid field in CDB %x", asc);

    /* MODE SELECT with another block size: refused on a disk */
    uint8_t sel[6] = { 0x15, 0x10, 0, 0, 12, 0 };
    uint8_t par[12] = { 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0x08, 0x00 };
    CHECK(run(&t, 0, sel, NULL, NULL, par, 12, 512) == SCSI_CHECK_CONDITION && t.block == 512, "disk keeps 512");

    /* LUN 1: INQUIRY qualifier 3, others LOGICAL UNIT NOT SUPPORTED */
    CHECK(run(&t, 1, inq, b, &n, NULL, 0, 512) == SCSI_GOOD && b[0] == 0x7F, "LUN 1 inquiry");
    CHECK(run(&t, 1, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "LUN 1 TUR");

    /* Write protection */
    scsi_medium(&t, &io, m.size, true);
    CHECK(run(&t, 0, wr, NULL, NULL, data, 1024, 512) == SCSI_CHECK_CONDITION, "write protected");
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_DATA_PROTECT && asc == 0x27, "data protect");
    uint8_t ms1[6] = { 0x1A, 0x08, 0x01, 0, 255, 0 };
    run(&t, 0, ms1, b, &n, NULL, 0, 512);
    CHECK(b[2] == 0x80, "WP in the mode header");
    scsi_medium(&t, &io, m.size, false);

    /* A read error: MEDIUM ERROR */
    m.fail = true;
    uint8_t rd10[10] = { 0x28, 0, 0, 0, 0, 4, 0, 0, 1, 0 };
    CHECK(run(&t, 0, rd10, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "read error");
    m.fail = false;
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_MEDIUM_ERROR && asc == 0x11, "medium error %x", asc);

    /* FORMAT UNIT with a defect list: header, list, done; the data stays */
    uint8_t fmt[6] = { 0x04, 0x10, 0, 0, 0, 0 };
    uint8_t list[12] = { 0, 0, 0, 8, 1, 2, 3, 4, 5, 6, 7, 8 };
    CHECK(run(&t, 0, fmt, NULL, NULL, list, 12, 5) == SCSI_GOOD, "format with a list");
    CHECK(!memcmp(m.data + 10 * 512, data, 1024), "format kept the data");

    /* SDTR: MESSAGE REJECT, then the command */
    scsi_select(&t, true);
    scsi_message_out(&t, 0xC0);
    uint8_t sdtr[5] = { 0x01, 0x03, 0x01, 50, 8 };
    for (int i = 0; i < 5; i++) {
        scsi_message_out(&t, sdtr[i]);
    }
    CHECK(t.phase == SCSI_PHASE_MSG_IN && scsi_message_in(&t) == 0x07 && t.phase == SCSI_PHASE_COMMAND, "SDTR rejected");
    CHECK(scsi_command(&t, tur, 6) == SCSI_PHASE_STATUS && scsi_status(&t) == SCSI_GOOD, "command after the reject");
    scsi_message_in(&t);

    /* ATN held after IDENTIFY: MESSAGE OUT again, the SDTR is a message
     * (not a command); ATN dropped: COMMAND
     */
    scsi_select(&t, true);
    scsi_attention(&t, true);
    scsi_message_out(&t, 0xC0);
    CHECK(t.phase == SCSI_PHASE_MSG_OUT, "ATN held: more messages");
    for (int i = 0; i < 5; i++) {
        scsi_message_out(&t, sdtr[i]);
    }
    CHECK(t.phase == SCSI_PHASE_MSG_IN && scsi_message_in(&t) == 0x07, "SDTR rejected under ATN");
    scsi_attention(&t, false);
    CHECK(t.phase == SCSI_PHASE_COMMAND && scsi_command(&t, tur, 6) == SCSI_PHASE_STATUS, "the command after ATN");
    scsi_status(&t);
    scsi_message_in(&t);
    scsi_select(&t, true);
    scsi_message_out(&t, 0x80);
    CHECK(t.phase == SCSI_PHASE_COMMAND, "a new selection forgets ATN");
    scsi_command(&t, tur, 6);
    scsi_status(&t);
    scsi_message_in(&t);

    /* The initiator lets go in the data phase: bus free, no UNIT ATTENTION */
    uint8_t rd1[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 4, 0 };
    scsi_select(&t, false);
    CHECK(scsi_command(&t, rd1, 10) == SCSI_PHASE_DATA_IN, "a read under way");
    scsi_release(&t);
    CHECK(t.phase == SCSI_PHASE_FREE && t.data_left == 0, "released");
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_GOOD, "ready after a release, no UA");

    /* Bus reset: UNIT ATTENTION again */
    scsi_bus_reset(&t);
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "UA after reset");
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_UNIT_ATTENTION && asc == 0x29, "reset UA");

    /* SCSI-1 style: no IDENTIFY, the LUN in the CDB */
    scsi_select(&t, false);
    uint8_t tur1[6] = { 0x00, 0x20, 0, 0, 0, 0 };
    CHECK(scsi_command(&t, tur1, 6) == SCSI_PHASE_STATUS && scsi_status(&t) == SCSI_CHECK_CONDITION, "LUN 1 from the CDB");
    scsi_message_in(&t);

    /* An unknown opcode and a vendor group */
    uint8_t bad[10] = { 0xC5 };
    CHECK(run(&t, 0, bad, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "vendor opcode");
    sense_key(&t, &asc);
    CHECK(asc == 0x20, "invalid opcode %x", asc);

    /* No device */
    scsi_target_t none;
    scsi_init(&none);
    CHECK(!scsi_select(&none, true), "nobody at an empty ID");
    free(m.data);
}

static void test_cdrom(void)
{
    uint64_t size = 300 * 2048 + 1024;  /* a partial last 2048-byte frame */
    mem_t m = { calloc(1, size), size, false };
    for (uint64_t i = 0; i < size; i++) {
        m.data[i] = (uint8_t)(i >> 9);
    }
    scsi_target_t t;
    scsi_drive_t d = { .type = SCSI_CDROM, .vendor = "TOSHIBA", .product = "CD-ROM XM-3401TA", .revision = "0283" };
    scsi_attach(&t, &d);
    scsi_io_t io = { mem_read, mem_write, &m };
    uint8_t b[4096], asc;
    uint32_t n;
    uint8_t tur[6] = { 0 };
    run(&t, 0, tur, b, &n, NULL, 0, 512);           /* power-on UA */
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "no disc");
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_NOT_READY && asc == 0x3A, "medium not present");
    scsi_medium(&t, &io, size, false);
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "disc in: UA");
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_UNIT_ATTENTION && asc == 0x28, "medium changed");

    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
    run(&t, 0, inq, b, &n, NULL, 0, 512);
    CHECK(b[0] == 5 && b[1] == 0x80, "CD-ROM, removable");

    /* 512-byte blocks: capacity rounds the partial block up, reads past the image give zeros */
    uint8_t cap[10] = { 0x25 };
    run(&t, 0, cap, b, &n, NULL, 0, 512);
    uint32_t last = (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
    CHECK(last == 300 * 4 + 2 - 1 && b[6] == 2, "capacity in 512s: %u", last);
    uint8_t rd[10] = { 0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0 };
    CHECK(run(&t, 0, rd, b, &n, NULL, 0, 512) == SCSI_GOOD && b[0] == 3 && b[511] == 3, "block 3");

    /* Writes refused */
    uint8_t wr[10] = { 0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0 };
    CHECK(run(&t, 0, wr, NULL, NULL, b, 512, 512) == SCSI_CHECK_CONDITION, "CD-ROM write");

    /* MODE SELECT to 2048, read a frame, a bus reset goes back to 512 */
    uint8_t sel[6] = { 0x15, 0x10, 0, 0, 12, 0 };
    uint8_t par[12] = { 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0x08, 0x00 };
    CHECK(run(&t, 0, sel, NULL, NULL, par, 12, 512) == SCSI_GOOD && t.block == 2048, "block 2048");
    rd[5] = 1;
    CHECK(run(&t, 0, rd, b, &n, NULL, 0, 4096) == SCSI_GOOD && n == 2048 && b[0] == 4 && b[2047] == 7, "frame 1");
    scsi_bus_reset(&t);
    CHECK(t.block == 512, "reset: 512 again");
    run(&t, 0, tur, b, &n, NULL, 0, 512);

    /* READ TOC: track 1 and the lead-out, LBA and MSF */
    uint8_t toc[10] = { 0x43, 0, 0, 0, 0, 0, 0, 0, 100, 0 };
    CHECK(run(&t, 0, toc, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 20, "toc %u", n);
    CHECK(b[1] == 18 && b[2] == 1 && b[3] == 1 && b[5] == 0x14 && b[6] == 1 && b[14] == 0xAA, "toc tracks");
    uint32_t lo = (uint32_t)b[16] << 24 | b[17] << 16 | b[18] << 8 | b[19];
    CHECK(lo == 1202, "lead-out at 512-byte LBA %u", lo);
    toc[1] = 0x02;
    run(&t, 0, toc, b, &n, NULL, 0, 512);
    CHECK(b[9] == 0 && b[10] == 2 && b[11] == 0 && b[17] == 0 && b[18] == 6 && b[19] == 1, "MSF: 0:2:0, lead-out 0:6:1 (301+150 frames)");

    /* Mode pages: 0D yes, 03 no */
    uint8_t ms[6] = { 0x1A, 0x08, 0x0D, 0, 255, 0 };
    CHECK(run(&t, 0, ms, b, &n, NULL, 0, 512) == SCSI_GOOD && b[4] == 0x0D && b[11] == 75, "page 0D");
    ms[2] = 0x03;
    CHECK(run(&t, 0, ms, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "no page 3 on a CD-ROM");

    /* The disc out: NOT READY */
    scsi_medium(&t, NULL, 0, false);
    run(&t, 0, tur, b, &n, NULL, 0, 512);
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION && sense_key(&t, &asc) == SCSI_SENSE_NOT_READY, "ejected");
    free(m.data);
}

static void test_removable(void)
{
    mem_t m = { calloc(1, 1474560), 1474560, false };
    scsi_target_t t;
    scsi_drive_t d = { .type = SCSI_REMOVABLE, .vendor = "TEAC", .product = "FC-1     HF   07", .revision = "RV B" };
    scsi_attach(&t, &d);
    scsi_io_t io = { mem_read, mem_write, &m };
    scsi_medium(&t, &io, m.size, false);
    uint8_t b[512];
    uint32_t n;
    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
    run(&t, 0, inq, b, &n, NULL, 0, 512);
    CHECK(b[0] == 0 && b[1] == 0x80, "direct access, removable");
    uint8_t ms[6] = { 0x1A, 0x08, 0x05, 0, 255, 0 };
    run(&t, 0, ms, b, &n, NULL, 0, 512);    /* UA */
    CHECK(run(&t, 0, ms, b, &n, NULL, 0, 512) == SCSI_GOOD, "page 5");
    CHECK(b[4] == 0x05 && b[4 + 3] == 500 % 256 && b[4 + 4] == 2 && b[4 + 5] == 18 && b[4 + 9] == 80, "1.44 MB: 80 x 2 x 18 at 500 kbit/s");
    free(m.data);
}

/* A SIMH .tap record of 512 bytes of `fill` at *at */
static void tap_record(uint8_t *img, uint32_t *at, uint8_t fill)
{
    static const uint8_t len[4] = { 0x00, 0x02, 0x00, 0x00 };   /* 512, little-endian */
    memcpy(img + *at, len, 4);
    memset(img + *at + 4, fill, 512);
    memcpy(img + *at + 516, len, 4);
    *at += 520;
}

static void tap_word(uint8_t *img, uint32_t *at, uint32_t v)
{
    img[*at] = (uint8_t)v;
    img[*at + 1] = (uint8_t)(v >> 8);
    img[*at + 2] = (uint8_t)(v >> 16);
    img[*at + 3] = (uint8_t)(v >> 24);
    *at += 4;
}

static void test_tape(void)
{
    /* file 0: records A B C; file 1: D E; an empty file; the end */
    uint8_t *img = calloc(1, 8192);
    uint32_t size = 0;
    tap_record(img, &size, 'A');
    tap_record(img, &size, 'B');
    tap_record(img, &size, 'C');
    tap_word(img, &size, 0);
    tap_record(img, &size, 'D');
    tap_record(img, &size, 'E');
    tap_word(img, &size, 0);
    tap_word(img, &size, 0);
    tap_word(img, &size, 0xFFFFFFFF);
    mem_t m = { img, size, false };
    scsi_target_t t;
    scsi_drive_t d = { .type = SCSI_TAPE, .vendor = "ARCHIVE", .product = "VIPER 150  21247", .revision = "-005",
                       .block = 512, .ansi = 1 };
    scsi_attach(&t, &d);
    scsi_io_t io = { mem_read, NULL, &m };
    scsi_medium(&t, &io, m.size, true);
    uint8_t b[4096], asc;
    uint32_t n;

    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 }, tur[6] = { 0 };
    CHECK(run(&t, 0, inq, b, &n, NULL, 0, 512) == SCSI_GOOD && b[0] == 0x01 && (b[1] & 0x80), "tape inquiry");
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "tape power-on UA");
    sense_key(&t, &asc);
    uint8_t limits[6] = { 0x05, 0, 0, 0, 0, 0 };
    CHECK(run(&t, 0, limits, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 6 && b[2] == 0x02 && b[3] == 0 && b[5] == 0,
          "block limits 512");

    /* Fixed blocks: a stream through the records, short at the filemark */
    uint8_t rd2[6] = { 0x08, 0x01, 0, 0, 2, 0 }, rd1[6] = { 0x08, 0x01, 0, 0, 1, 0 };
    uint8_t rs[6] = { 0x03, 0, 0, 0, 14, 0 };
    CHECK(run(&t, 0, rd2, b, &n, NULL, 0, 300) == SCSI_GOOD && n == 1024 && b[0] == 'A' && b[1023] == 'B',
          "read 2 blocks");
    CHECK(run(&t, 0, rd2, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION && n == 512 && b[0] == 'C', "short read: %u", n);
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && n == 14, "sense");
    CHECK(b[0] == 0xF0 && b[2] == 0x80 && b[6] == 1 && b[13] == 0x01, "FM, residue 1 block, ASCQ 01");
    CHECK((b[8] & 0x91) == 0x91 && !(b[9] & 0x08), "QIC status: FIL, WRP, not BOM (%02x %02x)", b[8], b[9]);
    CHECK(run(&t, 0, rd1, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 512 && b[0] == 'D', "past the mark: D");

    /* SPACE a filemark: to the empty file, whose read is the mark at once */
    uint8_t sp_fm[6] = { 0x11, 0x01, 0, 0, 1, 0 };
    CHECK(run(&t, 0, sp_fm, b, &n, NULL, 0, 512) == SCSI_GOOD, "space a filemark");
    CHECK(run(&t, 0, rd1, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION && n == 0, "empty file");
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && b[2] == 0x80 && b[6] == 1, "its mark");
    CHECK(run(&t, 0, rd1, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION && n == 0, "the end");
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && (b[2] & 0x4F) == 0x48 && b[13] == 0x05,
          "blank check, EOM, end of data (%02x %02x)", b[2], b[13]);
    CHECK((b[8] & 0x08) && (b[9] & 0x22) == 0x22, "QIC status: EOM, NDT, ERM (%02x %02x)", b[8], b[9]);

    /* REWIND: BOM; SPACE back from it: the beginning */
    uint8_t rew[6] = { 0x01, 0, 0, 0, 0, 0 }, sp_back[6] = { 0x11, 0x00, 0xFF, 0xFF, 0xFF, 0 };
    CHECK(run(&t, 0, rew, b, &n, NULL, 0, 512) == SCSI_GOOD, "rewind");
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && (b[9] & 0x88) == 0x88, "BOM after rewind (%02x)", b[9]);
    CHECK(run(&t, 0, sp_back, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "space back at the beginning");
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && (b[2] & 0x40) && b[13] == 0x04, "EOM, ASCQ 04");

    /* Variable records (MODE SELECT's block length 0): ILI unless SILI */
    uint8_t sel[6] = { 0x15, 0x10, 0, 0, 12, 0 }, par[12] = { 0, 0, 0x10, 8, 0x10, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(run(&t, 0, sel, NULL, NULL, par, 12, 512) == SCSI_GOOD && t.block == 0, "variable mode");
    uint8_t rdv[6] = { 0x08, 0x00, 0, 0x02, 0x58, 0 }, rdv_sili[6] = { 0x08, 0x02, 0, 0x02, 0x58, 0 };
    CHECK(run(&t, 0, rdv, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION && n == 512 && b[0] == 'A', "variable: ILI");
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && b[2] == 0x20 && b[6] == 88, "ILI, residue 88");
    CHECK(run(&t, 0, rdv_sili, b, &n, NULL, 0, 512) == SCSI_GOOD && n == 512 && b[0] == 'B', "SILI: B");
    par[10] = 0x02;                             /* back to 512 */
    CHECK(run(&t, 0, sel, NULL, NULL, par, 12, 512) == SCSI_GOOD && t.block == 512, "fixed mode");

    /* Never written */
    uint8_t wr[6] = { 0x0A, 0x01, 0, 0, 1, 0 }, wfm[6] = { 0x10, 0, 0, 0, 1, 0 };
    CHECK(run(&t, 0, wr, NULL, NULL, b, 512, 512) == SCSI_CHECK_CONDITION, "write refused");
    CHECK(sense_key(&t, &asc) == SCSI_SENSE_DATA_PROTECT, "data protect");
    CHECK(run(&t, 0, wfm, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "write filemarks refused");
    sense_key(&t, &asc);

    /* No cartridge: NOT READY, CNI */
    scsi_medium(&t, NULL, 0, true);
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "tape taken out");
    sense_key(&t, &asc);
    CHECK(run(&t, 0, tur, b, &n, NULL, 0, 512) == SCSI_CHECK_CONDITION, "no tape");
    CHECK(run(&t, 0, rs, b, &n, NULL, 0, 64) == SCSI_GOOD && (b[2] & 0x0F) == SCSI_SENSE_NOT_READY && (b[8] & 0x40),
          "not ready, CNI");
    free(img);
}

int main(void)
{
    test_disk();
    test_cdrom();
    test_removable();
    test_tape();
    printf("scsi   %d checks, %d failed\n", s_checks, s_failed);
    return s_failed != 0;
}

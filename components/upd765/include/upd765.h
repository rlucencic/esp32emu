/*
 * uPD765A floppy disk controller with DSK and extended DSK images, shared
 * by the Amstrad CPC (../esp32cpc) and the Spectrum +3 (../esp32zx), which
 * wire it up the same way: non-DMA, no terminal count, two drives. The IBM
 * PC (../esp32pc) wires it otherwise (upd765_wire(): DMA with terminal
 * count, the interrupt line, both unit select lines, multi-track
 * operation) and attaches raw sector images it keeps itself
 * (upd765_disk_attach()).
 *
 * The machine decodes its ports and calls upd765_status() (main status
 * register), upd765_read() / upd765_write() (data register) and
 * upd765_motor(); upd765_frame() once per video frame (the drive light).
 *
 * Images are read into memory; writes go back to the file with
 * upd765_disk_flush() (only the tracks that changed, unless a format
 * changed the layout: then the whole file, as EDSK). Disk calls not while
 * the machine runs.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define UPD765_DRIVES   2

void upd765_reset(void);
uint8_t upd765_status(void);
uint8_t upd765_read(void);
void upd765_write(uint8_t v);
void upd765_motor(bool on);
void upd765_frame(void);

/* The terminal count line, for a machine that drives it in non-DMA mode
 * (the Amstrad PCW, through port F8; the CPC and the +3 leave it
 * unconnected and never call this): a read or write in its execution
 * phase ends normally after the sector being moved, or before the next
 * one when none of its bytes has moved yet; one that has just ended at
 * EOT with "end of cylinder" (its result not read yet) ends normally, the
 * TC having come within the last sector's CRC bytes.
 */
void upd765_tc(void);

bool upd765_disk_insert(int drive, const char *path);
void upd765_disk_eject(int drive);
const char *upd765_disk_path(int drive);        /* NULL when empty */
bool upd765_disk_write_protected(int drive);
bool upd765_disk_dirty(void);                   /* something to flush */
void upd765_disk_flush(void);

/* A formatted blank disk: single-sided, `cyls` tracks of `sectors` 512-byte
 * sectors numbered from first_id, filled with $E5; first_sector (512
 * bytes, NULL: none) goes into track 0's first sector
 */
bool upd765_disk_create(const char *path, int cyls, int sectors, uint8_t first_id,
                        const uint8_t *first_sector);
/* The same with one or two sides (the PCW's 720 KB disks) */
bool upd765_disk_create_sides(const char *path, int cyls, int heads, int sectors, uint8_t first_id,
                              const uint8_t *first_sector);

/* What's on a disk, for the machine to look at (its free space), like the
 * other disk calls not while it runs. A track's sector IDs (R) in the
 * order they're on it: how many (up to max; 0: no such track)
 */
int upd765_disk_track_ids(int drive, int cyl, int head, uint8_t *ids, int max);
/* len bytes from offset in a sector, found on its track by R (a weak
 * sector: its first copy); false if it isn't there or is shorter (raw
 * images: always)
 */
bool upd765_disk_read(int drive, int cyl, int head, uint8_t r, uint32_t offset, void *buf, uint32_t len);

/* The "creator" field of EDSK files written ("esp32emu" by default) */
void upd765_set_creator(const char *name);

/* The PC's wiring; all of it optional, zeros keep the CPC's */
typedef struct {
    /* DMA (unless SPECIFY chose non-DMA): a sector's bytes to memory or from
     * it; returns how many moved, *tc when the DMA's count ran out (terminal
     * count: the command ends after this sector, normally)
     */
    int (*dma)(bool to_memory, uint8_t *buf, int len, bool *tc);
    void (*irq)(bool level);        /* the INT line: results, seeks, a reset */
    void (*seek)(int drive);        /* a step pulse (the PC's disk change line clears) */
    bool four_units;                /* both unit selects decoded: drives 2, 3 never ready */
    bool multitrack;                /* MT: a read or write goes on to head 1 */
    /* Non-DMA: INT from the execution phase's first byte to the result
     * (the chip's request for each byte, here all of them ready at once):
     * the PCW moves a sector in the NMI that raises
     */
    bool exec_int;
    /* Bit n: drive n has 80 cylinders and two sides (the PCW 8512's B:,
     * a 3" CF2DD): a 40-track image (up to 43) lies on its even
     * cylinders, as a 40-track disc does (the software steps twice)
     */
    uint8_t wide_drives;
    /* The PCW's drive lines: ready only while the motor turns (LocoScript
     * waits for "not ready" after stopping the motors); bit n: drive n's
     * track 0 signal only while it turns too (a 3.5" drive: the 9256's);
     * and the later PCWs' unit decoding (9256, 9512+, 10): unit 2 is drive
     * 1 and always ready, unit 3 both drives (here drive 0)
     */
    bool ready_motor;
    uint8_t motor_track0;
    bool pcw_units;
    /* Optional monotonic clock in microseconds for 300 RPM (200 ms/rev)
     * floppy rotation timing (READ ID angular position + sector search delay)
     */
    uint64_t (*clock_us)(void);
} upd765_wiring_t;

void upd765_wire(const upd765_wiring_t *wiring);

/* A raw image the machine keeps: cylinders x heads x sectors of 512 bytes,
 * sectors numbered from 1 on each track, read and written through `io`
 * (a format that keeps the layout writes its filler through it)
 */
typedef struct {
    bool (*read)(int drive, int c, int h, int r, uint8_t *buf);
    bool (*write)(int drive, int c, int h, int r, const uint8_t *buf);
} upd765_raw_t;

bool upd765_disk_attach(int drive, const upd765_raw_t *io, int cyls, int heads, int sectors, bool wp,
                        const char *path);

/* Whether the controller can read the disk in a drive now (default, and
 * after each insert: yes). No: the PC's data rate isn't the disk's, and a
 * read, write or READ ID finds no IDs ("missing address mark"), as on a
 * real one: how drivers tell a 720 KB disk from a 1.44 MB one
 */
void upd765_disk_readable(int drive, bool readable);

typedef struct {
    int light;                      /* drive accessed in the last ~0.3 s, -1 none */
    uint32_t reads[UPD765_DRIVES];  /* sectors read and written */
    uint32_t writes[UPD765_DRIVES];
    uint8_t track[UPD765_DRIVES];   /* head position */
    bool motor;
} upd765_status_t;

void upd765_disk_status(upd765_status_t *status);

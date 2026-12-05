/*
 * Free space on the Unix workstations' disks: Sun's disk label with UFS
 * (the 4.2BSD fast file system, SunOS 4) partitions, SGI's volume header
 * with EFS partitions (IRIX 3 to 5). Both big-endian on disk.
 *
 * Sources: the Sun label (dk_label: the geometry at 420, eight partitions
 * {cylinder, blocks} at 444, the magic 0xDABE at 508, the words XOR to 0)
 * and the UFS superblock (struct fs: at 8192 into the partition, the magic
 * 0x011954 at 1372, fs_dsize at 40, fs_fsize at 52, fs_frag at 56,
 * fs_minfree at 60, fs_cstotal {ndir, nbfree, nifree, nffree} at 192) as
 * NetBSD's sys/dev/sun/disklabel.h and sys/ufs/ffs/fs.h describe them; the
 * SGI volume header (magic 0x0BE5A941, the swap partition's number at 6,
 * sixteen partitions {blocks, first block, type} at 312) and the EFS
 * superblock (at 512 into the partition: sb_size at 0, sb_cgfsize at 8,
 * sb_cgisize at 12, sb_ncg at 18, the magic 0x072959/0x07295A at 28,
 * sb_tfree at 48) as NetBSD's sys/sys/bootblock.h and sys/fs/efs/efs_sb.h
 * do. Checked against SunOS 4.1.4's df on an installed disk (each partition
 * to the kilobyte) and the IRIX 5.3 and 4.0.4B CDs' EFS.
 */
#include <string.h>
#include "diskspace.h"

static uint32_t be16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* ---- UFS ---- */

bool diskspace_ufs(const diskspace_disk_t *d, uint64_t base, diskspace_t *out)
{
    /* The fields alone, not the 1376 bytes up to the magic: machines count
     * at insert, on the console's or the web server's small stack
     */
    uint8_t magic[4], geo[24], cs[16];
    if (!d->read(d->ctx, base + 8192 + 1372, magic, 4) || be32(magic) != 0x011954 ||
        !d->read(d->ctx, base + 8192 + 40, geo, sizeof(geo)) || !d->read(d->ctx, base + 8192 + 192, cs, sizeof(cs))) {
        return false;
    }
    uint32_t dsize = be32(geo), fsize = be32(geo + 12), frag = be32(geo + 16), minfree = be32(geo + 20);
    uint32_t nbfree = be32(cs + 4), nffree = be32(cs + 12);
    if (fsize < 512 || fsize > 65536 || (fsize & (fsize - 1)) || frag == 0 || frag > 8 || minfree > 99 ||
        dsize == 0) {
        return false;
    }
    uint64_t free = (uint64_t)nbfree * frag + nffree;
    if (free > dsize) {
        return false;
    }
    /* As df shows it: the reserve (minfree) is for root alone */
    uint64_t reserve = (uint64_t)dsize * minfree / 100;
    out->free = (free > reserve ? free - reserve : 0) * fsize;
    out->size = (uint64_t)dsize * fsize;
    if (d->size && base + out->size > d->size) {
        return false;
    }
    return true;
}

bool diskspace_sun_disk(const diskspace_disk_t *d, diskspace_t *out)
{
    uint8_t lab[512];
    if (!d->read(d->ctx, 0, lab, sizeof(lab)) || be16(lab + 508) != 0xDABE) {
        return false;
    }
    uint32_t x = 0;
    for (int i = 0; i < 512; i += 2) {
        x ^= be16(lab + i);
    }
    uint32_t nhead = be16(lab + 436), nsect = be16(lab + 438);
    if (x != 0 || nhead == 0 || nsect == 0) {
        return false;
    }
    /* Each partition with a UFS on it once: c (the whole disk) starts where
     * a does; b is swap by Sun's convention, and still holds the
     * installer's miniroot after an installation
     */
    uint64_t starts[8];
    int counted = 0;
    diskspace_t sum = { 0, 0 };
    for (int p = 0; p < 8; p++) {
        uint32_t cyl = be32(lab + 444 + 8 * p), blocks = be32(lab + 448 + 8 * p);
        uint64_t start = (uint64_t)cyl * nhead * nsect * 512;
        if (blocks == 0 || p == 1) {
            continue;
        }
        bool seen = false;
        for (int i = 0; i < counted; i++) {
            seen |= starts[i] == start;
        }
        diskspace_t one;
        if (seen || !diskspace_ufs(d, start, &one) || one.size > (uint64_t)blocks * 512) {
            continue;
        }
        starts[counted++] = start;
        sum.free += one.free;
        sum.size += one.size;
    }
    if (counted == 0) {
        return false;
    }
    *out = sum;
    return true;
}

/* ---- EFS ---- */

bool diskspace_efs(const diskspace_disk_t *d, uint64_t base, diskspace_t *out)
{
    uint8_t sb[56];
    if (!d->read(d->ctx, base + 512, sb, sizeof(sb))) {
        return false;
    }
    uint32_t magic = be32(sb + 28);
    if (magic != 0x072959 && magic != 0x07295A) {
        return false;
    }
    uint32_t size = be32(sb + 0), cgfsize = be32(sb + 8), cgisize = be16(sb + 12), ncg = be16(sb + 18);
    uint32_t tfree = be32(sb + 48);
    /* The data blocks: each cylinder group's less its inodes */
    uint64_t data = (uint64_t)ncg * (cgfsize > cgisize ? cgfsize - cgisize : 0);
    if (ncg == 0 || data == 0 || data > size || tfree > data) {
        return false;
    }
    out->free = (uint64_t)tfree * 512;
    out->size = data * 512;
    if (d->size && base + (uint64_t)size * 512 > d->size) {
        return false;
    }
    return true;
}

bool diskspace_sgi_disk(const diskspace_disk_t *d, diskspace_t *out)
{
    uint8_t vh[512];
    if (!d->read(d->ctx, 0, vh, sizeof(vh)) || be32(vh) != 0x0BE5A941) {
        return false;
    }
    uint32_t swap = be16(vh + 6);
    uint64_t starts[16];
    int counted = 0;
    diskspace_t sum = { 0, 0 };
    for (uint32_t p = 0; p < 16; p++) {
        const uint8_t *pt = vh + 312 + 12 * p;
        uint32_t blocks = be32(pt), first = be32(pt + 4), type = be32(pt + 8);
        /* The volume header (0) and the whole volume (6) aren't
         * filesystems; swap holds the installer's miniroot afterwards
         */
        if (blocks == 0 || type == 0 || type == 6 || p == swap) {
            continue;
        }
        uint64_t start = (uint64_t)first * 512;
        bool seen = false;
        for (int i = 0; i < counted; i++) {
            seen |= starts[i] == start;
        }
        diskspace_t one;
        if (seen || !diskspace_efs(d, start, &one) || one.size > (uint64_t)blocks * 512) {
            continue;
        }
        starts[counted++] = start;
        sum.free += one.free;
        sum.size += one.size;
    }
    if (counted == 0) {
        return false;
    }
    *out = sum;
    return true;
}

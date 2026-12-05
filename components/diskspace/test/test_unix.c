/*
 * Sun disk labels with UFS, SGI volume headers with EFS: disks made here
 * (the figures SunOS 4.1.4's df gave for an installed SUN0424: / 15487 KB,
 * 10597 available; the same layout), or image files given as arguments
 * (each one's count printed)
 */
#include "test.h"

/* test.h's check, with the figures printed when it fails */
static int s_checks;

#define CHECK(cond, ...) do { s_checks++; TEST_CHECK(cond); if (!(cond)) { fprintf(stderr, "  "); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* A UFS superblock at base + 8192 */
static void ufs(uint8_t *disk, uint64_t base, uint32_t dsize, uint32_t nbfree, uint32_t nffree)
{
    uint8_t *sb = disk + base + 8192;
    put32(sb + 40, dsize);
    put32(sb + 48, 8192);       /* bsize */
    put32(sb + 52, 1024);       /* fsize */
    put32(sb + 56, 8);          /* frag */
    put32(sb + 60, 10);         /* minfree */
    put32(sb + 196, nbfree);
    put32(sb + 204, nffree);
    put32(sb + 1372, 0x011954);
}

static void sun_label(uint8_t *disk, const uint32_t cyl[8], const uint32_t blocks[8])
{
    memset(disk, 0, 512);
    memcpy(disk, "test disk cyl 100 alt 2 hd 9 sec 80", 35);
    put16(disk + 436, 9);       /* nhead */
    put16(disk + 438, 80);      /* nsect */
    for (int p = 0; p < 8; p++) {
        put32(disk + 444 + 8 * p, cyl[p]);
        put32(disk + 448 + 8 * p, blocks[p]);
    }
    put16(disk + 508, 0xDABE);
    uint32_t x = 0;
    for (int i = 0; i < 510; i += 2) {
        x ^= (uint32_t)disk[i] << 8 | disk[i + 1];
    }
    put16(disk + 510, x);
}

static void test_sun(void)
{
    /* a at 0 (the root of the real disk: dsize 15487, nbfree 1517,
     * nffree 9: 12145 KB free, 10597 available), b swap holding a UFS (the
     * miniroot), c the whole disk, g at cylinder 60
     */
    uint64_t size = 100ull * 720 * 512;
    test_image_t im = { calloc(1, size), size };
    uint32_t cyl[8] = { 0, 30, 0, 0, 0, 0, 60, 0 };
    uint32_t blocks[8] = { 30 * 720, 30 * 720, 100 * 720, 0, 0, 0, 40 * 720, 0 };
    sun_label(im.data, cyl, blocks);
    ufs(im.data, 0, 15487, 1517, 9);
    ufs(im.data, 30ull * 720 * 512, 6439, 58, 6);
    ufs(im.data, 60ull * 720 * 512, 14000, 1000, 0);
    diskspace_disk_t d = test_disk(&im);
    diskspace_t s;
    CHECK(diskspace_ufs(&d, 0, &s) && s.free == 10597ull * 1024 && s.size == 15487ull * 1024,
          "root as df: %llu of %llu", (unsigned long long)s.free, (unsigned long long)s.size);
    CHECK(diskspace_sun_disk(&d, &s), "the disk");
    uint64_t g_avail = (8000 - 1400) * 1024ull;
    CHECK(s.free == 10597ull * 1024 + g_avail && s.size == (15487ull + 14000) * 1024,
          "a and g, not b or c: %llu of %llu", (unsigned long long)s.free, (unsigned long long)s.size);

    /* A broken checksum: no label */
    im.data[100] ^= 1;
    CHECK(!diskspace_sun_disk(&d, &s), "bad checksum refused");
    im.data[100] ^= 1;
    /* A superblock with more free than its size: refused, the disk's other partitions still count */
    put32(im.data + 60ull * 720 * 512 + 8192 + 196, 2000000);
    CHECK(diskspace_sun_disk(&d, &s) && s.size == 15487ull * 1024, "insane partition left out");
    free(im.data);
}

/* An EFS superblock at base + 512 */
static void efs(uint8_t *disk, uint64_t base, uint32_t ncg, uint32_t cgfsize, uint32_t cgisize, uint32_t tfree)
{
    uint8_t *sb = disk + base + 512;
    put32(sb + 0, ncg * cgfsize + 100);
    put32(sb + 8, cgfsize);
    put16(sb + 12, cgisize);
    put16(sb + 18, ncg);
    put32(sb + 28, 0x07295A);
    put32(sb + 48, tfree);
}

static void sgi_pt(uint8_t *vh, int p, uint32_t blocks, uint32_t first, uint32_t type)
{
    put32(vh + 312 + 12 * p, blocks);
    put32(vh + 316 + 12 * p, first);
    put32(vh + 320 + 12 * p, type);
}

static void test_sgi(void)
{
    uint64_t size = 64ull << 20;
    test_image_t im = { calloc(1, size), size };
    put32(im.data, 0x0BE5A941);
    put16(im.data + 6, 1);                  /* swap: partition 1 */
    sgi_pt(im.data, 0, 60000, 4096, 5);     /* root (old EFS's type) */
    sgi_pt(im.data, 1, 40000, 64096, 3);    /* swap: holds a miniroot's EFS */
    sgi_pt(im.data, 6, 20000, 104096, 7);   /* usr (EFS's type) */
    sgi_pt(im.data, 8, 4096, 0, 0);         /* the volume header */
    sgi_pt(im.data, 10, 131072, 0, 6);      /* the whole volume */
    efs(im.data, 4096ull * 512, 7, 8000, 32, 1000);
    efs(im.data, 64096ull * 512, 4, 8000, 32, 500);
    efs(im.data, 104096ull * 512, 2, 8000, 32, 3000);
    diskspace_disk_t d = test_disk(&im);
    diskspace_t s;
    CHECK(diskspace_efs(&d, 4096ull * 512, &s) && s.free == 1000 * 512 && s.size == 7ull * 7968 * 512, "root EFS");
    CHECK(diskspace_sgi_disk(&d, &s) && s.free == 4000 * 512 && s.size == 9ull * 7968 * 512,
          "root and usr, not swap: %llu of %llu", (unsigned long long)s.free, (unsigned long long)s.size);
    im.data[0] = 0;
    CHECK(!diskspace_sgi_disk(&d, &s), "no volume header");
    free(im.data);
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        for (int i = 1; i < argc; i++) {
            test_image_t im = test_load(argv[i]);
            diskspace_disk_t d = test_disk(&im);
            diskspace_t s;
            if (diskspace_sun_disk(&d, &s)) {
                printf("%s: Sun label, UFS: %llu KB free of %llu KB\n", argv[i], (unsigned long long)(s.free >> 10),
                       (unsigned long long)(s.size >> 10));
            } else if (diskspace_sgi_disk(&d, &s)) {
                printf("%s: SGI volume, EFS: %llu KB free of %llu KB\n", argv[i], (unsigned long long)(s.free >> 10),
                       (unsigned long long)(s.size >> 10));
            } else {
                printf("%s: neither\n", argv[i]);
            }
            free(im.data);
        }
        return 0;
    }
    test_sun();
    test_sgi();
    printf("unix   %d checks, %d failed\n", s_checks, test_failures);
    return test_failures != 0;
}

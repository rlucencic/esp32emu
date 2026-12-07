/*
 * dsprun: a DSP56001 test runner (dsp56k.h). Loads a56's output ("P 0100
 * 56F400" lines, a56.out), runs it from P:$0100 (mode 0: internal P: RAM
 * under 64K words of external memory in each space, no wait states) until
 * STOP or a limit, and prints the machine's state as JSON.
 *
 *   dsprun [options] a56.out
 *     --set REG=HEX     a register before the run (A, B as 56-bit hex; X0 X1
 *                       Y0 Y1 A0 A1 A2 B0 B1 B2 R0-7 N0-7 M0-7 SR OMR LA LC SP)
 *     --mem S:ADDR=HEX  a memory word before the run (S: X, Y, P)
 *     --dump S:ADDR:N   memory words to print after it
 *     --pc HEX          the start (default 100)
 *     --mode N          the mode pins (default 0)
 *     --bcr HEX         the BCR (default 0: no wait states)
 *     --max N           instructions at most (default 1000000)
 *     --trace           each instruction on stderr
 *     --irqa CLK        assert IRQA at that clock (level) ...
 *   dsprun --dis W0 [W1]  disassemble one instruction (its words in hex)
 *   dsprun --dis-stdin    the same for each "W0 W1" line on stdin
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsp56k.h"

static uint32_t s_x[65536], s_y[65536], s_p[65536];
static dsp56k_t s_d;

static int space_of(char c)
{
    switch (c) {
    case 'X': case 'x': return DSP56K_X;
    case 'Y': case 'y': return DSP56K_Y;
    default: return DSP56K_P;
    }
}

static void set_reg(const char *name, const char *hex)
{
    uint64_t v = strtoull(hex, NULL, 16);
    dsp56k_t *d = &s_d;
    if (!strcmp(name, "A")) { dsp56k_set_acc(d, 0, (int64_t)(v << 8) >> 8); return; }
    if (!strcmp(name, "B")) { dsp56k_set_acc(d, 1, (int64_t)(v << 8) >> 8); return; }
    if (!strcmp(name, "X0")) { d->x0 = (int32_t)((uint32_t)v << 8) >> 8; return; }
    if (!strcmp(name, "X1")) { d->x1 = (int32_t)((uint32_t)v << 8) >> 8; return; }
    if (!strcmp(name, "Y0")) { d->y0 = (int32_t)((uint32_t)v << 8) >> 8; return; }
    if (!strcmp(name, "Y1")) { d->y1 = (int32_t)((uint32_t)v << 8) >> 8; return; }
    if (!strcmp(name, "SR")) { d->sr = (uint16_t)v; d->scale = (uint8_t)((v >> 10) & 3); if (d->scale == 3) d->scale = 0; return; }
    if (!strcmp(name, "OMR")) { d->omr = (uint8_t)v; return; }
    if (!strcmp(name, "LA")) { d->la = (uint16_t)v; return; }
    if (!strcmp(name, "LC")) { d->lc = (uint16_t)v; return; }
    if (!strcmp(name, "SP")) { d->sp = (uint8_t)v; return; }
    if ((name[0] == 'R' || name[0] == 'N' || name[0] == 'M') && name[1] >= '0' && name[1] <= '7' && !name[2]) {
        uint16_t *r = name[0] == 'R' ? d->r : name[0] == 'N' ? d->n : d->m;
        r[name[1] - '0'] = (uint16_t)v;
        return;
    }
    fprintf(stderr, "dsprun: unknown register %s\n", name);
    exit(2);
}

static void load(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        exit(2);
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char sp;
        unsigned a, w;
        if (sscanf(line, " %c %x %x", &sp, &a, &w) == 3 && strchr("XYPxyp", sp)) {
            dsp56k_poke(&s_d, space_of(sp), (uint16_t)a, w);
        }
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "--dis-stdin")) {     /* lines "W0 W1" in, "N TEXT" out */
        char line[64], buf[128];
        unsigned w0, w1;
        while (fgets(line, sizeof(line), stdin)) {
            if (sscanf(line, "%x %x", &w0, &w1) == 2) {
                int n = dsp56k_disassemble_words(w0, w1, 0, buf, sizeof(buf));
                printf("%d %s\n", n, buf);
            }
        }
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "--dis")) {
        uint32_t w0 = (uint32_t)strtoul(argv[2], NULL, 16), w1 = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 16) : 0;
        char buf[128];
        int n = dsp56k_disassemble_words(w0, w1, 0, buf, sizeof(buf));
        printf("%d %s\n", n, buf);
        return 0;
    }
    uint16_t pc = 0x100;
    int mode = 0;
    long max = 1000000;
    bool trace = false;
    uint16_t bcr = 0;
    const char *sets[64], *mems[64], *dumps[64], *prog = NULL;
    int nsets = 0, nmems = 0, ndumps = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--set") && i + 1 < argc) {
            sets[nsets++] = argv[++i];
        } else if (!strcmp(argv[i], "--mem") && i + 1 < argc) {
            mems[nmems++] = argv[++i];
        } else if (!strcmp(argv[i], "--dump") && i + 1 < argc) {
            dumps[ndumps++] = argv[++i];
        } else if (!strcmp(argv[i], "--pc") && i + 1 < argc) {
            pc = (uint16_t)strtoul(argv[++i], NULL, 16);
        } else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            mode = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--bcr") && i + 1 < argc) {
            bcr = (uint16_t)strtoul(argv[++i], NULL, 16);
        } else if (!strcmp(argv[i], "--max") && i + 1 < argc) {
            max = atol(argv[++i]);
        } else if (!strcmp(argv[i], "--trace")) {
            trace = true;
        } else {
            prog = argv[i];
        }
    }
    dsp56k_init(&s_d, NULL);
    dsp56k_map(&s_d, DSP56K_X, 0, 65536, s_x);
    dsp56k_map(&s_d, DSP56K_Y, 0, 65536, s_y);
    dsp56k_map(&s_d, DSP56K_P, 0, 65536, s_p);
    dsp56k_set_reset(&s_d, false, mode);
    s_d.bcr = bcr;
    s_d.ws[0] = (uint8_t)((bcr >> 12) & 15);
    s_d.ws[1] = (uint8_t)((bcr >> 8) & 15);
    s_d.ws[2] = (uint8_t)((bcr >> 4) & 15);
    s_d.ws[3] = (uint8_t)(bcr & 15);
    if (prog) {
        load(prog);
    }
    for (int i = 0; i < nmems; i++) {
        char sp;
        unsigned a, w;
        if (sscanf(mems[i], "%c:%x=%x", &sp, &a, &w) == 3) {
            dsp56k_poke(&s_d, space_of(sp), (uint16_t)a, w);
        }
    }
    for (int i = 0; i < nsets; i++) {
        char name[16];
        const char *eq = strchr(sets[i], '=');
        if (!eq || eq - sets[i] >= (int)sizeof(name)) {
            continue;
        }
        memcpy(name, sets[i], (size_t)(eq - sets[i]));
        name[eq - sets[i]] = 0;
        set_reg(name, eq + 1);
    }
    s_d.pc = pc;
    long n = 0;
    while (n < max && s_d.wait_state != 2) {
        if (trace) {
            char buf[128];
            dsp56k_disassemble(&s_d, s_d.pc, buf, sizeof(buf));
            fprintf(stderr, "%04X  %-40s A=%014" PRIX64 " B=%014" PRIX64 " SR=%04X\n", s_d.pc, buf,
                    (uint64_t)dsp56k_acc(&s_d, 0) & UINT64_C(0xFFFFFFFFFFFFFF),
                    (uint64_t)dsp56k_acc(&s_d, 1) & UINT64_C(0xFFFFFFFFFFFFFF), s_d.sr);
        }
        dsp56k_step(&s_d);
        n++;
    }
    dsp56k_t *d = &s_d;
    printf("{\"A\":\"%014" PRIX64 "\",\"B\":\"%014" PRIX64 "\"", (uint64_t)dsp56k_acc(d, 0) & UINT64_C(0xFFFFFFFFFFFFFF),
           (uint64_t)dsp56k_acc(d, 1) & UINT64_C(0xFFFFFFFFFFFFFF));
    printf(",\"X0\":\"%06X\",\"X1\":\"%06X\",\"Y0\":\"%06X\",\"Y1\":\"%06X\"", (unsigned)d->x0 & 0xFFFFFF,
           (unsigned)d->x1 & 0xFFFFFF, (unsigned)d->y0 & 0xFFFFFF, (unsigned)d->y1 & 0xFFFFFF);
    for (int i = 0; i < 8; i++) {
        printf(",\"R%d\":\"%04X\",\"N%d\":\"%04X\",\"M%d\":\"%04X\"", i, d->r[i], i, d->n[i], i, d->m[i]);
    }
    printf(",\"SR\":\"%04X\",\"OMR\":\"%02X\",\"SP\":\"%02X\",\"SSH\":\"%04X\",\"SSL\":\"%04X\",\"LA\":\"%04X\",\"LC\":\"%04X\"",
           d->sr, d->omr, d->sp, d->ssh[d->sp & 15], d->ssl[d->sp & 15], d->la, d->lc);
    printf(",\"PC\":\"%04X\",\"clk\":%" PRIu64 ",\"insns\":%u,\"stopped\":%s,\"illegal\":%u", d->pc, d->clk, d->insns,
           d->wait_state == 2 ? "true" : "false", d->illegal_seen);
    for (int i = 0; i < ndumps; i++) {
        char sp;
        unsigned a, cnt;
        if (sscanf(dumps[i], "%c:%x:%u", &sp, &a, &cnt) == 3) {
            for (unsigned k = 0; k < cnt; k++) {
                printf(",\"%c:%04X\":\"%06X\"", sp, (a + k) & 0xFFFF,
                       dsp56k_peek(d, space_of(sp), (uint16_t)(a + k)));
            }
        }
    }
    printf("}\n");
    return 0;
}

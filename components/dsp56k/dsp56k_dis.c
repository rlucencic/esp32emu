/*
 * DSP56001 disassembler (dsp56k.h): Motorola's syntax as ASM56000 takes it
 * ("MAC X0,Y0,A X:(R0)+,X0 Y:(R4)+,Y0"), from the same fields as the core's
 * decoder (dsp56k.c). Unknown and reserved words come out as "DC $xxxxxx".
 */
#include <stdio.h>
#include <string.h>
#include "dsp56k.h"

typedef struct {
    char *p;
    int left;
} out_t;

static void put(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#include <stdarg.h>
static void put(out_t *o, const char *fmt, ...)
{
    if (o->left <= 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->p, (size_t)o->left, fmt, ap);
    va_end(ap);
    if (n > 0) {
        if (n >= o->left) {
            n = o->left - 1;
        }
        o->p += n;
        o->left -= n;
    }
}

static const char *reg6(unsigned c)
{
    static const char *const low[0x10] = {
        NULL, NULL, NULL, NULL, "X0", "X1", "Y0", "Y1", "A0", "B0", "A2", "B2", "A1", "B1", "A", "B" };
    static const char *const rn[8] = { "R0", "R1", "R2", "R3", "R4", "R5", "R6", "R7" };
    static const char *const nn[8] = { "N0", "N1", "N2", "N3", "N4", "N5", "N6", "N7" };
    static const char *const mn[8] = { "M0", "M1", "M2", "M3", "M4", "M5", "M6", "M7" };
    static const char *const ctl[8] = { NULL, "SR", "OMR", "SP", "SSH", "SSL", "LA", "LC" };
    if (c < 0x10) {
        return low[c];
    }
    if (c < 0x18) {
        return rn[c & 7];
    }
    if (c < 0x20) {
        return nn[c & 7];
    }
    if (c < 0x28) {
        return mn[c & 7];
    }
    if (c >= 0x38) {
        return ctl[c & 7];
    }
    return NULL;
}

static const char *const s_cc[16] = { "CC", "GE", "NE", "PL", "NN", "EC", "LC", "GT",
                                      "CS", "LT", "EQ", "MI", "NR", "ES", "LS", "LE" };

/* An effective address MMMRRR as text; *ext its extension word if it takes
 * one (absolute: X:$1234 style done by the caller with the space) */
static bool ea_text(out_t *o, unsigned mmmrrr, unsigned ext, bool *used, bool long_abs)
{
    unsigned mmm = (mmmrrr >> 3) & 7, r = mmmrrr & 7;
    switch (mmm) {
    case 0: put(o, "(R%u)-N%u", r, r); return true;
    case 1: put(o, "(R%u)+N%u", r, r); return true;
    case 2: put(o, "(R%u)-", r); return true;
    case 3: put(o, "(R%u)+", r); return true;
    case 4: put(o, "(R%u)", r); return true;
    case 5: put(o, "(R%u+N%u)", r, r); return true;
    case 7: put(o, "-(R%u)", r); return true;
    default:
        if (r == 0) {
            put(o, long_abs ? ">$%X" : "$%X", ext & 0xFFFF);
            *used = true;
            return true;
        }
        return false;
    }
}

/* A memory operand "X:ea" / "#$xxxxxx" (immediate) */
static bool mem_text(out_t *o, char space, unsigned mmmrrr, unsigned ext, bool *used, bool allow_imm)
{
    if (mmmrrr == 0x34) {
        if (!allow_imm) {
            return false;
        }
        put(o, "#>$%X", ext & 0xFFFFFF);
        *used = true;
        return true;
    }
    put(o, "%c:", space);
    return ea_text(o, mmmrrr, ext, used, true);
}

static const char *alu_text(unsigned op, char *buf)
{
    static const char *const ab[2] = { "A", "B" }, *const ba[2] = { "B", "A" };
    int db = (op >> 3) & 1;
    if (op & 0x80) {
        static const char *const q[8][2] = { { "X0", "X0" }, { "Y0", "Y0" }, { "X1", "X0" }, { "Y1", "Y0" },
                                             { "X0", "Y1" }, { "Y0", "X0" }, { "X1", "Y0" }, { "Y1", "X1" } };
        static const char *const nm[4] = { "MPY", "MPYR", "MAC", "MACR" };
        const char *const *qq = q[(op >> 4) & 7];
        sprintf(buf, "%s %s%s,%s,%s", nm[op & 3], (op & 4) ? "-" : "", qq[0], qq[1], ab[db]);
        return buf;
    }
    unsigned jjj = (op >> 4) & 7, kkk = op & 7;
    if (jjj < 2) {
        static const char *const n0[8] = { NULL, "TFR", "ADDR", "TST", NULL, "CMP", "SUBR", "CMPM" };
        static const char *const n1[8] = { "ADD", "RND", "ADDL", "CLR", "SUB", NULL, "SUBL", "NOT" };
        const char *n = jjj ? n1[kkk] : n0[kkk];
        if (!n) {
            if (jjj == 0 && kkk == 0 && !db) {
                return "";                              /* MOVE */
            }
            return NULL;
        }
        if ((jjj == 0 && kkk == 3) || (jjj == 1 && (kkk == 1 || kkk == 3 || kkk == 7))) {
            sprintf(buf, "%s %s", n, ab[db]);
        } else {
            sprintf(buf, "%s %s,%s", n, ba[db], ab[db]);
        }
        return buf;
    }
    if (jjj < 4) {
        const char *src = jjj == 2 ? "X" : "Y";
        static const char *const n2[8] = { "ADD", "ADC", "ASR", "LSR", "SUB", "SBC", "ABS", "ROR" };
        static const char *const n3[8] = { "ADD", "ADC", "ASL", "LSL", "SUB", "SBC", "NEG", "ROL" };
        const char *n = jjj == 2 ? n2[kkk] : n3[kkk];
        if (kkk == 2 || kkk == 3 || kkk == 6 || kkk == 7) {
            sprintf(buf, "%s %s", n, ab[db]);
        } else {
            sprintf(buf, "%s %s,%s", n, src, ab[db]);
        }
        return buf;
    }
    static const char *const srcs[4] = { "X0", "Y0", "X1", "Y1" };
    static const char *const n4[8] = { "ADD", "TFR", "OR", "EOR", "SUB", "CMP", "AND", "CMPM" };
    sprintf(buf, "%s %s,%s", n4[kkk], srcs[jjj - 4], ab[db]);
    return buf;
}

/* The parallel move as text; false for a reserved encoding */
static bool move_text(out_t *o, unsigned w, unsigned ext, bool *used)
{
    unsigned top = w >> 20;
    unsigned ea = (w >> 8) & 0x3F;
    if (top == 0) {                                     /* class II */
        const char *acc = (w >> 16) & 1 ? "B" : "A";
        if ((ea >> 3) == 6) {
            return false;                               /* (register indirect only) */
        }
        if (!(w & 0x8000)) {
            put(o, "%s,X:", acc);
            if (!ea_text(o, ea, ext, used, true)) {
                return false;
            }
            put(o, " X0,%s", acc);
        } else {
            put(o, "Y0,%s %s,Y:", acc, acc);
            if (!ea_text(o, ea, ext, used, true)) {
                return false;
            }
        }
        return true;
    }
    if (top == 1) {
        bool write = (w >> 15) & 1;
        if (!(w & 0x4000)) {
            static const char *const ff[4] = { "X0", "X1", "A", "B" };
            const char *xr = ff[(w >> 18) & 3], *s2 = (w >> 17) & 1 ? "B" : "A", *d2 = (w & 0x10000) ? "Y1" : "Y0";
            if (write) {
                if (!mem_text(o, 'X', ea, ext, used, true)) {
                    return false;
                }
                put(o, ",%s %s,%s", xr, s2, d2);
            } else {
                put(o, "%s,", xr);
                if (!mem_text(o, 'X', ea, ext, used, false)) {
                    return false;
                }
                put(o, " %s,%s", s2, d2);
            }
        } else {
            static const char *const ff[4] = { "Y0", "Y1", "A", "B" };
            const char *s1 = (w >> 19) & 1 ? "B" : "A", *d1 = (w & 0x40000) ? "X1" : "X0", *yr = ff[(w >> 16) & 3];
            put(o, "%s,%s ", s1, d1);
            if (write) {
                if (!mem_text(o, 'Y', ea, ext, used, true)) {
                    return false;
                }
                put(o, ",%s", yr);
            } else {
                put(o, "%s,", yr);
                if (!mem_text(o, 'Y', ea, ext, used, false)) {
                    return false;
                }
            }
        }
        return true;
    }
    if (top == 2 || top == 3) {
        if (((w >> 18) & 7) || top == 3) {
            unsigned code = (w >> 16) & 0x1F;
            const char *r = reg6(code);
            if (!r || code >= 0x20) {
                return false;
            }
            put(o, "#$%X,%s", (w >> 8) & 0xFF, r);
            return true;
        }
        unsigned e = (w >> 13) & 0x1F, dd = (w >> 8) & 0x1F;
        if (e == 0 && dd == 0) {
            return true;
        }
        if (e == 2) {
            static const char *const fmt[4] = { "(R%u)-N%u", "(R%u)+N%u", "(R%u)-", "(R%u)+" };
            unsigned r = (w >> 8) & 7, mm = (w >> 11) & 3;
            if ((w >> 13) != 0x102) {
                return false;
            }
            put(o, fmt[mm], r, r);
            return true;
        }
        const char *se = reg6(e), *sd = reg6(dd);
        if (!se || !sd) {
            return false;
        }
        put(o, "%s,%s", se, sd);
        return true;
    }
    if (top >= 4 && top <= 7) {
        bool write = (w >> 15) & 1;
        if (top == 4 && !(w & 0x40000)) {
            static const char *const lll[8] = { "A10", "B10", "X", "Y", "A", "B", "AB", "BA" };
            const char *r = lll[((w >> 17) & 4) | ((w >> 16) & 3)];
            if (write) {
                put(o, "L:");
                if (w & 0x4000) {
                    if (ea == 0x34 || !ea_text(o, ea, ext, used, true)) {
                        return false;
                    }
                } else {
                    put(o, "<$%X", ea);
                }
                put(o, ",%s", r);
            } else {
                put(o, "%s,L:", r);
                if (w & 0x4000) {
                    if (ea == 0x34 || !ea_text(o, ea, ext, used, true)) {
                        return false;
                    }
                } else {
                    put(o, "<$%X", ea);
                }
            }
            return true;
        }
        char sp = (w >> 19) & 1 ? 'Y' : 'X';
        unsigned code = ((w >> 17) & 0x18) | ((w >> 16) & 7);
        const char *r = reg6(code);
        if (!r || code >= 0x20) {
            return false;
        }
        if (write) {
            if (w & 0x4000) {
                if (!mem_text(o, sp, ea, ext, used, true)) {
                    return false;
                }
            } else {
                put(o, "%c:<$%X", sp, ea);
            }
            put(o, ",%s", r);
        } else {
            put(o, "%s,", r);
            if (w & 0x4000) {
                if (!mem_text(o, sp, ea, ext, used, false)) {
                    return false;
                }
            } else {
                put(o, "%c:<$%X", sp, ea);
            }
        }
        return true;
    }
    static const char *const ee[4] = { "X0", "X1", "A", "B" }, *const ff[4] = { "Y0", "Y1", "A", "B" };
    static const char *const mmf[4] = { "(R%u)", "(R%u)+N%u", "(R%u)-", "(R%u)+" };
    unsigned xrn = (w >> 8) & 7, yrn = ((w >> 13) & 3) | (xrn < 4 ? 4 : 0);
    char xa[24], ya[24];
    snprintf(xa, sizeof(xa), mmf[(w >> 11) & 3], xrn, xrn);
    snprintf(ya, sizeof(ya), mmf[(w >> 20) & 3], yrn, yrn);
    if ((w >> 15) & 1) {
        put(o, "X:%s,%s ", xa, ee[(w >> 18) & 3]);
    } else {
        put(o, "%s,X:%s ", ee[(w >> 18) & 3], xa);
    }
    if ((w >> 22) & 1) {
        put(o, "Y:%s,%s", ya, ff[(w >> 16) & 3]);
    } else {
        put(o, "%s,Y:%s", ff[(w >> 16) & 3], ya);
    }
    return true;
}

/* A bit or J*bit operand: X:<$aa, X:ea, X:<<$FFxx, register */
static bool bit_op_text(out_t *o, unsigned w, unsigned ext, bool *used)
{
    unsigned form = (w >> 14) & 3, f6 = (w >> 8) & 0x3F;
    char sp = (w >> 6) & 1 ? 'Y' : 'X';
    switch (form) {
    case 0: put(o, "%c:<$%X", sp, f6); return true;
    case 1: put(o, "%c:", sp); return f6 != 0x34 && ea_text(o, f6, ext, used, true);
    case 2: put(o, "%c:<<$%X", sp, 0xFFC0 + f6); return true;
    default: {
        const char *r = reg6(f6);
        if (!r) {
            return false;
        }
        put(o, "%s", r);
        return true;
    }
    }
}

static int dis(unsigned w, unsigned w1, out_t *o)
{
    bool used = false;
    char buf[48];
    unsigned top = w >> 20;
    w &= 0xFFFFFF;
    if (top != 0 || ((w >> 17) == 4 && !(w & 0x4000))) {
        const char *a = alu_text(w & 0xFF, buf);
        if (!a) {
            return 0;
        }
        out_t mv = *o;
        char movebuf[80];
        out_t m = { movebuf, sizeof(movebuf) };
        movebuf[0] = 0;
        if (!move_text(&m, w, w1, &used)) {
            return 0;
        }
        (void)mv;
        if (!*a) {
            put(o, movebuf[0] ? "MOVE %s" : "MOVE", movebuf);
        } else if (movebuf[0]) {
            put(o, "%s %s", a, movebuf);
        } else {
            put(o, "%s", a);
        }
        return used ? 2 : 1;
    }
    unsigned b = (w >> 16) & 0xF;
    switch (b) {
    case 0x0:
        switch (w) {
        case 0x000000: put(o, "NOP"); return 1;
        case 0x000004: put(o, "RTI"); return 1;
        case 0x000005: put(o, "ILLEGAL"); return 1;
        case 0x000006: put(o, "SWI"); return 1;
        case 0x00000C: put(o, "RTS"); return 1;
        case 0x000084: put(o, "RESET"); return 1;
        case 0x000086: put(o, "WAIT"); return 1;
        case 0x000087: put(o, "STOP"); return 1;
        case 0x00008C: put(o, "ENDDO"); return 1;
        default: break;
        }
        if (((w & 0xFF00FC) == 0x0000B8 || (w & 0xFF00FC) == 0x0000F8) && (w & 3) != 3) {
            static const char *const ee[3] = { "MR", "CCR", "OMR" };
            put(o, "%s #$%X,%s", (w & 0x40) ? "ORI" : "ANDI", (w >> 8) & 0xFF, ee[w & 3]);
            return 1;
        }
        return 0;
    case 0x1:
        if ((w & 0xFFFFC7) == 0x018040) {
            static const char *const jj[4] = { "X0", "Y0", "X1", "Y1" };
            put(o, "DIV %s,%s", jj[(w >> 4) & 3], (w >> 3) & 1 ? "B" : "A");
            return 1;
        }
        if ((w & 0xFFF8F7) == 0x01D815) {
            put(o, "NORM R%u,%s", (w >> 8) & 7, (w >> 3) & 1 ? "B" : "A");
            return 1;
        }
        return 0;
    case 0x2: case 0x3: {
        if ((w & 0x0880) || (b == 2 && (w & 0x0707))) {
            return 0;
        }
        static const char *const src[8] = { "B", NULL, NULL, NULL, "X0", "Y0", "X1", "Y1" };
        unsigned jd = (w >> 3) & 0xF;
        const char *s = src[jd >> 1], *dd = (jd & 1) ? "B" : "A";
        if (!s) {
            return 0;
        }
        if ((jd >> 1) == 0) {
            s = (jd & 1) ? "A" : "B";
        }
        put(o, "T%s %s,%s", s_cc[(w >> 12) & 0xF], s, dd);
        if (b == 3) {
            put(o, " R%u,R%u", (w >> 8) & 7, w & 7);
        }
        return 1;
    }
    case 0x4:
        if ((w & 0xFFE0F0) == 0x044010) {
            static const char *const fmt[4] = { "(R%u)-N%u", "(R%u)+N%u", "(R%u)-", "(R%u)+" };
            unsigned r = (w >> 8) & 7;
            put(o, "LUA ");
            put(o, fmt[(w >> 11) & 3], r, r);
            put(o, ",%c%u", (w & 8) ? 'N' : 'R', w & 7);
            return 1;
        }
        if ((w & 0xFF40E0) == 0x0440A0) {
            const char *e = reg6((w >> 8) & 0x3F), *c = reg6(0x20 | (w & 0x1F));
            if (!e || !c) {
                return 0;
            }
            if (w & 0x8000) {
                put(o, "MOVEC %s,%s", e, c);
            } else {
                put(o, "MOVEC %s,%s", c, e);
            }
            return 1;
        }
        return 0;
    case 0x5: {
        const char *c = reg6(0x20 | (w & 0x1F));
        if (!c || !(w & 0x20)) {
            return 0;
        }
        if (w & 0x80) {
            if ((w & 0x60) != 0x20) {
                return 0;
            }
            put(o, "MOVEC #$%X,%s", (w >> 8) & 0xFF, c);
            return 1;
        }
        char sp = (w >> 6) & 1 ? 'Y' : 'X';
        unsigned f6 = (w >> 8) & 0x3F;
        bool write = (w >> 15) & 1;
        put(o, "MOVEC ");
        if (!write) {
            put(o, "%s,", c);
        }
        if (w & 0x4000) {
            if (!mem_text(o, sp, f6, w1, &used, write)) {
                return 0;
            }
        } else {
            put(o, "%c:<$%X", sp, f6);
        }
        if (write) {
            put(o, ",%s", c);
        }
        return used ? 2 : 1;
    }
    case 0x6: {
        bool rep = (w & 0x20) != 0;
        unsigned form = (w >> 14) & 3, f6 = (w >> 8) & 0x3F;
        if (w & 0x80) {
            if ((w & 0xF0) != 0x80 && (w & 0xF0) != 0xA0) {
                return 0;
            }
            put(o, "%s #$%X", rep ? "REP" : "DO", ((w >> 8) & 0xFF) | ((w & 0xF) << 8));
        } else {
            char sp = (w >> 6) & 1 ? 'Y' : 'X';
            if (form == 3 ? (w & 0xDF) != 0 : (w & 0x9F) != 0 || form == 2) {
                return 0;
            }
            put(o, "%s ", rep ? "REP" : "DO");
            if (form == 3) {
                const char *r = reg6(f6);
                if (!r) {
                    return 0;
                }
                put(o, "%s", r);
            } else if (form == 0) {
                put(o, "%c:<$%X", sp, f6);
            } else {
                if (!rep && (f6 >> 3) == 6) {
                    return 0;
                }
                put(o, "%c:", sp);
                if (f6 == 0x34 || !ea_text(o, f6, w1, &used, true)) {
                    return 0;
                }
            }
        }
        if (rep) {
            return used ? 2 : 1;
        }
        put(o, ",$%X", (w1 + 1) & 0xFFFF);
        return 2;
    }
    case 0x7: {
        const char *r = reg6(w & 0x3F);
        unsigned f6 = (w >> 8) & 0x3F;
        bool write = (w >> 15) & 1;
        if (!r || ((w & 0x4000) ? (w & 0xC0) != 0x80 : (w & 0xC0) != 0)) {
            return 0;
        }
        put(o, "MOVEM ");
        if (!write) {
            put(o, "%s,", r);
        }
        if (w & 0x4000) {
            if (!mem_text(o, 'P', f6, w1, &used, false)) {
                return 0;
            }
        } else {
            put(o, "P:<$%X", f6);
        }
        if (write) {
            put(o, ",%s", r);
        }
        return used ? 2 : 1;
    }
    case 0x8: case 0x9: {
        char ps = (w >> 16) & 1 ? 'Y' : 'X';
        bool write = (w >> 15) & 1;
        unsigned kind = (w >> 6) & 3, f6 = (w >> 8) & 0x3F, pp = 0xFFC0 + (w & 0x3F);
        char per[16];
        snprintf(per, sizeof(per), "%c:<<$%X", ps, pp);
        put(o, "MOVEP ");
        if (kind == 0) {
            const char *r = reg6(f6);
            if (!r) {
                return 0;
            }
            if (write) {
                put(o, "%s,%s", r, per);
            } else {
                put(o, "%s,%s", per, r);
            }
            return 1;
        }
        char ms = kind == 1 ? 'P' : kind == 3 ? 'Y' : 'X';
        if (write) {
            if (!mem_text(o, ms, f6, w1, &used, true)) {
                return 0;
            }
            put(o, ",%s", per);
        } else {
            put(o, "%s,", per);
            if (!mem_text(o, ms, f6, w1, &used, false)) {
                return 0;
            }
        }
        return used ? 2 : 1;
    }
    case 0xA: case 0xB: {
        bool sub = b == 0xB;
        unsigned form = (w >> 14) & 3;
        if (form == 3 && (w & 0x80)) {
            unsigned f6 = (w >> 8) & 0x3F;
            if (f6 == 0x34) {
                return 0;
            }
            if ((w & 0xF0) == 0x80 && !(w & 0xF)) {
                put(o, "%s ", sub ? "JSR" : "JMP");
            } else if ((w & 0xF0) == 0xA0) {
                put(o, "%s%s ", sub ? "JS" : "J", s_cc[w & 0xF]);
            } else {
                return 0;
            }
            return ea_text(o, f6, w1, &used, true) ? (used ? 2 : 1) : 0;
        }
        bool jbit = form == 3 ? (w & 0x40) == 0 : (w & 0x80) != 0;
        bool set = (w >> 5) & 1;
        unsigned bit = w & 0x1F;
        if (bit > 23 || (form == 3 && (w & 0x80))) {
            return 0;
        }
        if (jbit) {
            if (form == 1 && ((w >> 11) & 7) == 6) {
                return 0;
            }
            put(o, "%s #%u,", sub ? (set ? "JSSET" : "JSCLR") : (set ? "JSET" : "JCLR"), bit);
            bool u2 = false;
            if (!bit_op_text(o, w, 0, &u2)) {
                return 0;
            }
            put(o, ",$%X", w1 & 0xFFFF);
            return 2;
        }
        put(o, "%s #%u,", sub ? (set ? "BTST" : "BCHG") : (set ? "BSET" : "BCLR"), bit);
        if (!bit_op_text(o, w, w1, &used)) {
            return 0;
        }
        return used ? 2 : 1;
    }
    case 0xC: case 0xD:
        if (w & 0xF000) {
            return 0;
        }
        put(o, "%s <$%X", b == 0xD ? "JSR" : "JMP", w & 0xFFF);
        return 1;
    default:
        put(o, "%s%s <$%X", b == 0xF ? "JS" : "J", s_cc[(w >> 12) & 0xF], w & 0xFFF);
        return 1;
    }
}

int dsp56k_disassemble_words(uint32_t w0, uint32_t w1, uint16_t addr, char *buf, int len)
{
    (void)addr;
    out_t o = { buf, len };
    if (len > 0) {
        buf[0] = 0;
    }
    int n = dis((unsigned)(w0 & 0xFFFFFF), (unsigned)(w1 & 0xFFFFFF), &o);
    if (n == 0) {
        o.p = buf;
        o.left = len;
        put(&o, "DC $%06X", (unsigned)(w0 & 0xFFFFFF));
        return 1;
    }
    return n;
}

int dsp56k_disassemble(const dsp56k_t *d, uint16_t addr, char *buf, int len)
{
    return dsp56k_disassemble_words(dsp56k_peek(d, DSP56K_P, addr), dsp56k_peek(d, DSP56K_P, (uint16_t)(addr + 1)),
                                    addr, buf, len);
}

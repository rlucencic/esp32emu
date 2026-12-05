/*
 * A text terminal on a serial line (term.h): the grid, the control
 * characters and a VT100/ANSI subset (ESC [ n A B C D, H f, J, K; m and
 * other final characters taken and ignored; ESC c), Gallant 12x22 glyphs,
 * the keyboard's keys as a US layout terminal sends them.
 */
#include <string.h>
#include "term.h"

void term_clear(term_t *t)
{
    memset(t->cell, ' ', sizeof(t->cell));
    t->cx = t->cy = 0;
    t->esc = 0;
    t->version++;
}

void term_init(term_t *t, int pic_w, int pic_h, uint16_t fg, uint16_t bg)
{
    memset(t, 0, sizeof(*t));
    t->pic_w = pic_w;
    t->pic_h = pic_h;
    t->origin_x = (pic_w - TERM_COLS * TERM_CELL_W) / 2;
    t->origin_y = (pic_h - TERM_ROWS * TERM_CELL_H) / 2;
    t->fg = fg;
    t->bg = bg;
    term_clear(t);
}

static void scroll(term_t *t)
{
    memmove(t->cell[0], t->cell[1], (TERM_ROWS - 1) * TERM_COLS);
    memset(t->cell[TERM_ROWS - 1], ' ', TERM_COLS);
}

static void line_feed(term_t *t)
{
    if (t->cy == TERM_ROWS - 1) {
        scroll(t);
    } else {
        t->cy++;
    }
}

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* A CSI sequence's final character */
static void csi(term_t *t, uint8_t f)
{
    int n = t->nparam > 0 && t->param[0] > 0 ? t->param[0] : 1;
    switch (f) {
    case 'A': t->cy = clamp(t->cy - n, 0, TERM_ROWS - 1); break;
    case 'B': t->cy = clamp(t->cy + n, 0, TERM_ROWS - 1); break;
    case 'C': t->cx = clamp(t->cx + n, 0, TERM_COLS - 1); break;
    case 'D': t->cx = clamp(t->cx - n, 0, TERM_COLS - 1); break;
    case 'H':
    case 'f':
        t->cy = clamp((t->nparam > 0 && t->param[0] > 0 ? t->param[0] : 1) - 1, 0, TERM_ROWS - 1);
        t->cx = clamp((t->nparam > 1 && t->param[1] > 0 ? t->param[1] : 1) - 1, 0, TERM_COLS - 1);
        break;
    case 'J':                       /* 0: to the end, 1: to here, 2: all */
        if (t->nparam == 0 || t->param[0] == 0) {
            memset(&t->cell[t->cy][t->cx], ' ', (size_t)(TERM_COLS - t->cx));
            for (int r = t->cy + 1; r < TERM_ROWS; r++) {
                memset(t->cell[r], ' ', TERM_COLS);
            }
        } else if (t->param[0] == 1) {
            for (int r = 0; r < t->cy; r++) {
                memset(t->cell[r], ' ', TERM_COLS);
            }
            memset(t->cell[t->cy], ' ', (size_t)t->cx + 1);
        } else {
            memset(t->cell, ' ', sizeof(t->cell));
        }
        break;
    case 'K':                       /* 0: to the end of the line, 1: to here, 2: the line */
        if (t->nparam == 0 || t->param[0] == 0) {
            memset(&t->cell[t->cy][t->cx], ' ', (size_t)(TERM_COLS - t->cx));
        } else if (t->param[0] == 1) {
            memset(t->cell[t->cy], ' ', (size_t)t->cx + 1);
        } else {
            memset(t->cell[t->cy], ' ', TERM_COLS);
        }
        break;
    default:                        /* m (attributes) and the rest: taken, not shown */
        break;
    }
}

void term_put(term_t *t, uint8_t c)
{
    t->version++;
    if (t->esc == 1) {
        if (c == '[') {
            t->esc = 2;
            t->nparam = 0;
            memset(t->param, 0, sizeof(t->param));
        } else {
            t->esc = 0;
            if (c == 'c') {
                term_clear(t);
            }
        }
        return;
    }
    if (t->esc == 2) {
        if (c >= '0' && c <= '9') {
            if (t->nparam == 0) {
                t->nparam = 1;
            }
            int *p = &t->param[t->nparam - 1];
            *p = *p < 1000 ? *p * 10 + (c - '0') : *p;
        } else if (c == ';') {
            if (t->nparam == 0) {
                t->nparam = 1;
            }
            if (t->nparam < 8) {
                t->nparam++;
            }
        } else if (c == '?') {
            /* (private sequences: their parameters taken, ignored) */
        } else if (c >= 0x40 && c <= 0x7E) {
            csi(t, c);
            t->esc = 0;
        } else {
            t->esc = 0;
        }
        return;
    }
    switch (c) {
    case '\r':
        t->cx = 0;
        break;
    case '\n':
    case 0x0B:
        line_feed(t);
        break;
    case 0x08:
        if (t->cx > 0) {
            t->cx--;
        }
        break;
    case '\t':
        t->cx = clamp((t->cx / 8 + 1) * 8, 0, TERM_COLS - 1);
        break;
    case 0x0C:                      /* form feed: a clear screen */
        memset(t->cell, ' ', sizeof(t->cell));
        t->cx = t->cy = 0;
        break;
    case 0x1B:
        t->esc = 1;
        break;
    case 0x07:                      /* bell: not heard */
    case 0x00:
    case 0x7F:
        break;
    default:
        if (c < 0x20) {
            break;
        }
        if (t->cx >= TERM_COLS) {   /* wrap at the right edge */
            t->cx = 0;
            line_feed(t);
        }
        t->cell[t->cy][t->cx++] = c;
        break;
    }
}

void term_render_line(const term_t *t, int y, uint16_t *dst)
{
    int row = y - t->origin_y;
    if (row < 0 || row >= TERM_ROWS * TERM_CELL_H) {
        for (int x = 0; x < t->pic_w; x++) {
            dst[x] = t->bg;
        }
        return;
    }
    int r = row / TERM_CELL_H, line = row % TERM_CELL_H;
    uint16_t *p = dst;
    for (int x = 0; x < t->origin_x; x++) {
        *p++ = t->bg;
    }
    for (int c = 0; c < TERM_COLS; c++) {
        uint16_t bits = term_gallant12x22[t->cell[r][c] * TERM_CELL_H + line];
        /* the cursor: an underline under its cell (the last two lines) */
        if (r == t->cy && c == (t->cx < TERM_COLS ? t->cx : TERM_COLS - 1) && line >= TERM_CELL_H - 3 &&
            line < TERM_CELL_H - 1) {
            bits = 0xFFF0;
        }
        for (int b = 0; b < TERM_CELL_W; b++) {
            *p++ = (bits & (0x8000 >> b)) ? t->fg : t->bg;
        }
    }
    for (int x = t->origin_x + TERM_COLS * TERM_CELL_W; x < t->pic_w; x++) {
        *p++ = t->bg;
    }
}

/* ---- The keyboard: HID usages (US layout) to what a terminal sends ---- */

static const char s_plain[0x39] = {
    [0x1E] = '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
    [0x28] = '\r', 0x1B, 0x08, '\t', ' ', '-', '=', '[', ']', '\\', '#', ';', '\'', '`', ',', '.', '/',
};
static const char s_shifted[0x39] = {
    [0x1E] = '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',
    [0x28] = '\r', 0x1B, 0x08, '\t', ' ', '_', '+', '{', '}', '|', '~', ':', '"', '~', '<', '>', '?',
};

int term_key(uint8_t usage, bool shift, bool ctrl, uint8_t out[4])
{
    if (usage >= 0x04 && usage <= 0x1D) {                   /* letters */
        uint8_t ch = (uint8_t)((shift ? 'A' : 'a') + usage - 0x04);
        out[0] = ctrl ? (uint8_t)(ch & 0x1F) : ch;
        return 1;
    }
    if (usage >= 0x4F && usage <= 0x52) {                   /* the cursor keys: right left down up */
        static const char dir[4] = { 'C', 'D', 'B', 'A' };
        out[0] = 0x1B;
        out[1] = '[';
        out[2] = (uint8_t)dir[usage - 0x4F];
        return 3;
    }
    if (usage == 0x4C) {                                    /* Delete */
        out[0] = 0x7F;
        return 1;
    }
    if (usage < sizeof(s_plain) && s_plain[usage]) {
        char ch = shift ? s_shifted[usage] : s_plain[usage];
        if (ctrl && ch >= '@' && ch <= '_') {
            ch &= 0x1F;
        } else if (ctrl && ch == ' ') {
            ch = 0;
        }
        out[0] = (uint8_t)ch;
        return 1;
    }
    return 0;
}

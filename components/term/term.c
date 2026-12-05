/*
 * A text terminal on a serial line (term.h): the grid, the control
 * characters and what a VT100 (DEC's VT100 User Guide, EK-VT100-UG) and
 * Sun's console do of ANSI X3.64: cursor moves (A B C D, H f, G d, E F),
 * erasing (J K X), the scrolling region (r) with index and reverse index
 * (LF, ESC D, ESC M, ESC E), inserting and deleting lines (L M) and
 * characters (@ P), SGR (m: bold, underline, reverse), ESC 7 / ESC 8, ESC
 * [ ? 25 l/h (the cursor), ESC [ s (Sun's reset), ESC c; other finals taken and ignored. Gallant
 * 12x22 glyphs, the keyboard's keys as a US layout terminal sends them.
 */
#include <string.h>
#include "term.h"

static void reset_state(term_t *t)
{
    t->cx = t->cy = 0;
    t->cur_attr = 0;
    t->top = 0;
    t->bottom = TERM_ROWS - 1;
    t->saved_cx = t->saved_cy = 0;
    t->saved_attr = 0;
    t->cursor_hidden = false;
    t->esc = 0;
    t->private_seq = false;
}

void term_clear(term_t *t)
{
    memset(t->cell, ' ', sizeof(t->cell));
    memset(t->attr, 0, sizeof(t->attr));
    reset_state(t);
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
    t->bold_fg = 0xFFFF;
    term_clear(t);
}

static void blank_row(term_t *t, int r)
{
    memset(t->cell[r], ' ', TERM_COLS);
    memset(t->attr[r], 0, TERM_COLS);
}

static void blank_cells(term_t *t, int r, int from, int n)
{
    if (from < 0) {
        n += from;
        from = 0;
    }
    if (from + n > TERM_COLS) {
        n = TERM_COLS - from;
    }
    if (n > 0) {
        memset(&t->cell[r][from], ' ', (size_t)n);
        memset(&t->attr[r][from], 0, (size_t)n);
    }
}

/* Rows top..bottom move up n (blank rows in at the bottom) */
static void scroll_up(term_t *t, int top, int bottom, int n)
{
    if (n > bottom - top + 1) {
        n = bottom - top + 1;
    }
    int keep = bottom - top + 1 - n;
    if (keep > 0) {
        memmove(t->cell[top], t->cell[top + n], (size_t)keep * TERM_COLS);
        memmove(t->attr[top], t->attr[top + n], (size_t)keep * TERM_COLS);
    }
    for (int r = bottom - n + 1; r <= bottom; r++) {
        blank_row(t, r);
    }
}

/* Rows top..bottom move down n (blank rows in at the top) */
static void scroll_down(term_t *t, int top, int bottom, int n)
{
    if (n > bottom - top + 1) {
        n = bottom - top + 1;
    }
    int keep = bottom - top + 1 - n;
    if (keep > 0) {
        memmove(t->cell[top + n], t->cell[top], (size_t)keep * TERM_COLS);
        memmove(t->attr[top + n], t->attr[top], (size_t)keep * TERM_COLS);
    }
    for (int r = top; r < top + n; r++) {
        blank_row(t, r);
    }
}

/* Index: down a row, scrolling the region at its bottom margin */
static void line_feed(term_t *t)
{
    if (t->cy == t->bottom) {
        scroll_up(t, t->top, t->bottom, 1);
    } else if (t->cy < TERM_ROWS - 1) {
        t->cy++;
    }
}

/* Reverse index: up a row, scrolling the region down at its top margin */
static void reverse_index(term_t *t)
{
    if (t->cy == t->top) {
        scroll_down(t, t->top, t->bottom, 1);
    } else if (t->cy > 0) {
        t->cy--;
    }
}

static int clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void sgr(term_t *t)
{
    if (t->nparam == 0) {
        t->cur_attr = 0;
        return;
    }
    for (int i = 0; i < t->nparam; i++) {
        switch (t->param[i]) {
        case 0:
            t->cur_attr = 0;
            break;
        case 1:
            t->cur_attr |= TERM_BOLD;
            break;
        case 4:
            t->cur_attr |= TERM_UNDERLINE;
            break;
        case 7:
            t->cur_attr |= TERM_REVERSE;
            break;
        case 22:
            t->cur_attr &= (uint8_t)~TERM_BOLD;
            break;
        case 24:
            t->cur_attr &= (uint8_t)~TERM_UNDERLINE;
            break;
        case 27:
            t->cur_attr &= (uint8_t)~TERM_REVERSE;
            break;
        default:                    /* blink, colours: not shown */
            break;
        }
    }
}

/* A CSI sequence's final character */
static void csi(term_t *t, uint8_t f)
{
    int p0 = t->nparam > 0 ? t->param[0] : 0;
    int n = p0 > 0 ? p0 : 1;
    if (t->private_seq) {           /* ESC [ ? ...: the cursor's visibility; the rest taken */
        if (p0 == 25 && (f == 'h' || f == 'l')) {
            t->cursor_hidden = f == 'l';
        }
        return;
    }
    switch (f) {
    case 'A':
        t->cy = clamp(t->cy - n, t->cy >= t->top ? t->top : 0, TERM_ROWS - 1);
        break;
    case 'B':
        t->cy = clamp(t->cy + n, 0, t->cy <= t->bottom ? t->bottom : TERM_ROWS - 1);
        break;
    case 'C':
        t->cx = clamp(t->cx + n, 0, TERM_COLS - 1);
        break;
    case 'D':
        t->cx = clamp((t->cx < TERM_COLS ? t->cx : TERM_COLS - 1) - n, 0, TERM_COLS - 1);
        break;
    case 'E':                       /* next line */
        t->cy = clamp(t->cy + n, 0, TERM_ROWS - 1);
        t->cx = 0;
        break;
    case 'F':                       /* previous line */
        t->cy = clamp(t->cy - n, 0, TERM_ROWS - 1);
        t->cx = 0;
        break;
    case 'G':                       /* column */
        t->cx = clamp(n - 1, 0, TERM_COLS - 1);
        break;
    case 'd':                       /* row */
        t->cy = clamp(n - 1, 0, TERM_ROWS - 1);
        break;
    case 'H':
    case 'f':
        t->cy = clamp((t->nparam > 0 && t->param[0] > 0 ? t->param[0] : 1) - 1, 0, TERM_ROWS - 1);
        t->cx = clamp((t->nparam > 1 && t->param[1] > 0 ? t->param[1] : 1) - 1, 0, TERM_COLS - 1);
        break;
    case 'J': {                     /* 0: to the end, 1: to here, 2: all */
        int cx = t->cx < TERM_COLS ? t->cx : TERM_COLS - 1;
        if (p0 == 0) {
            blank_cells(t, t->cy, cx, TERM_COLS - cx);
            for (int r = t->cy + 1; r < TERM_ROWS; r++) {
                blank_row(t, r);
            }
        } else if (p0 == 1) {
            for (int r = 0; r < t->cy; r++) {
                blank_row(t, r);
            }
            blank_cells(t, t->cy, 0, cx + 1);
        } else {
            for (int r = 0; r < TERM_ROWS; r++) {
                blank_row(t, r);
            }
        }
        break;
    }
    case 'K': {                     /* 0: to the end of the line, 1: to here, 2: the line */
        int cx = t->cx < TERM_COLS ? t->cx : TERM_COLS - 1;
        if (p0 == 0) {
            blank_cells(t, t->cy, cx, TERM_COLS - cx);
        } else if (p0 == 1) {
            blank_cells(t, t->cy, 0, cx + 1);
        } else {
            blank_row(t, t->cy);
        }
        break;
    }
    case 'X':                       /* erase characters */
        blank_cells(t, t->cy, t->cx, n);
        break;
    case 'L':                       /* insert lines (inside the region) */
        if (t->cy >= t->top && t->cy <= t->bottom) {
            scroll_down(t, t->cy, t->bottom, n);
            t->cx = 0;
        }
        break;
    case 'M':                       /* delete lines */
        if (t->cy >= t->top && t->cy <= t->bottom) {
            scroll_up(t, t->cy, t->bottom, n);
            t->cx = 0;
        }
        break;
    case '@': {                     /* insert blank characters */
        int cx = t->cx < TERM_COLS ? t->cx : TERM_COLS - 1;
        int k = n < TERM_COLS - cx ? n : TERM_COLS - cx;
        memmove(&t->cell[t->cy][cx + k], &t->cell[t->cy][cx], (size_t)(TERM_COLS - cx - k));
        memmove(&t->attr[t->cy][cx + k], &t->attr[t->cy][cx], (size_t)(TERM_COLS - cx - k));
        blank_cells(t, t->cy, cx, k);
        break;
    }
    case 'P': {                     /* delete characters */
        int cx = t->cx < TERM_COLS ? t->cx : TERM_COLS - 1;
        int k = n < TERM_COLS - cx ? n : TERM_COLS - cx;
        memmove(&t->cell[t->cy][cx], &t->cell[t->cy][cx + k], (size_t)(TERM_COLS - cx - k));
        memmove(&t->attr[t->cy][cx], &t->attr[t->cy][cx + k], (size_t)(TERM_COLS - cx - k));
        blank_cells(t, t->cy, TERM_COLS - k, k);
        break;
    }
    case 'r': {                     /* the scrolling region; the cursor home */
        int top = (t->nparam > 0 && t->param[0] > 0 ? t->param[0] : 1) - 1;
        int bottom = (t->nparam > 1 && t->param[1] > 0 ? t->param[1] : TERM_ROWS) - 1;
        top = clamp(top, 0, TERM_ROWS - 1);
        bottom = clamp(bottom, 0, TERM_ROWS - 1);
        if (top < bottom) {
            t->top = top;
            t->bottom = bottom;
            t->cx = t->cy = 0;
        }
        break;
    }
    case 'm':
        sgr(t);
        break;
    case 's':                       /* Sun's console: reset (termcap's rs, SunOS's reset): the
                                     * whole screen scrolls again, attributes off; the text stays */
        t->top = 0;
        t->bottom = TERM_ROWS - 1;
        t->cur_attr = 0;
        t->cursor_hidden = false;
        break;
    default:                        /* the rest: taken, not shown */
        break;
    }
}

void term_put(term_t *t, uint8_t c)
{
    t->version++;
    if (t->esc == 3) {                  /* ESC # n, ESC ( c, ESC ) c: taken */
        t->esc = 0;
        return;
    }
    if (t->esc == 1) {
        t->esc = 0;
        switch (c) {
        case '[':
            t->esc = 2;
            t->nparam = 0;
            t->private_seq = false;
            memset(t->param, 0, sizeof(t->param));
            break;
        case 'c':
            term_clear(t);
            break;
        case 'D':                       /* index */
            line_feed(t);
            break;
        case 'E':                       /* next line */
            t->cx = 0;
            line_feed(t);
            break;
        case 'M':                       /* reverse index */
            reverse_index(t);
            break;
        case '7':
            t->saved_cx = t->cx;
            t->saved_cy = t->cy;
            t->saved_attr = t->cur_attr;
            break;
        case '8':
            t->cx = t->saved_cx;
            t->cy = t->saved_cy;
            t->cur_attr = t->saved_attr;
            break;
        case '#':
        case '(':
        case ')':
            t->esc = 3;
            break;
        default:                        /* ESC = and ESC > (keypad modes) and the rest */
            break;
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
            t->private_seq = true;
        } else if (c >= 0x40 && c <= 0x7E) {
            csi(t, c);
            t->esc = 0;
        } else if (c < 0x20 && c != 0x1B) {
            /* a control character inside a sequence acts and the sequence goes on (VT100) */
            uint8_t esc = (uint8_t)t->esc;
            t->esc = 0;
            term_put(t, c);
            t->esc = esc;
        } else {
            t->esc = c == 0x1B ? 1 : 0;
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
        if (t->cx >= TERM_COLS) {
            t->cx = TERM_COLS - 1;
        }
        if (t->cx > 0) {
            t->cx--;
        }
        break;
    case '\t':
        t->cx = clamp((t->cx / 8 + 1) * 8, 0, TERM_COLS - 1);
        break;
    case 0x0C:                          /* form feed: a clear screen */
        for (int r = 0; r < TERM_ROWS; r++) {
            blank_row(t, r);
        }
        t->cx = t->cy = 0;
        break;
    case 0x1B:
        t->esc = 1;
        break;
    case 0x07:                          /* bell: not heard */
    case 0x00:
    case 0x7F:
        break;
    default:
        if (c < 0x20) {
            break;
        }
        if (t->cx >= TERM_COLS) {       /* wrap at the right edge */
            t->cx = 0;
            line_feed(t);
        }
        t->cell[t->cy][t->cx] = c;
        t->attr[t->cy][t->cx++] = t->cur_attr;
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
    int ccx = t->cx < TERM_COLS ? t->cx : TERM_COLS - 1;
    for (int c = 0; c < TERM_COLS; c++) {
        uint8_t a = t->attr[r][c];
        uint16_t bits = term_gallant12x22[t->cell[r][c] * TERM_CELL_H + line];
        if ((a & TERM_UNDERLINE) && line == TERM_CELL_H - 2) {
            bits = 0xFFF0;
        }
        /* the cursor: an underline under its cell (the last lines but one) */
        if (!t->cursor_hidden && r == t->cy && c == ccx && line >= TERM_CELL_H - 3 && line < TERM_CELL_H - 1) {
            bits ^= 0xFFF0;
        }
        uint16_t fg = (a & TERM_BOLD) ? t->bold_fg : t->fg, bg = t->bg;
        if (a & TERM_REVERSE) {
            uint16_t s = fg;
            fg = bg;
            bg = s;
        }
        for (int b = 0; b < TERM_CELL_W; b++) {
            *p++ = (bits & (0x8000 >> b)) ? fg : bg;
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

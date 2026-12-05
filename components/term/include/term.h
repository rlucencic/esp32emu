#pragma once

/*
 * A text terminal on a serial line, drawn into the machine's picture: what
 * a workstation with no framebuffer talks to (the SPARCstation 1's ttya;
 * later the Indigo's serial console). Not the machine's hardware: the
 * device plugged into its serial port, shown on the screen until the
 * machine has a framebuffer of its own.
 *
 * Characters come in with term_put() (from the line, as sent); the
 * terminal keeps a grid of cells, understands the control characters (CR,
 * LF, BS, TAB, BEL, FF) and a VT100/ANSI subset (cursor moves and
 * positioning, erasing, ESC c), scrolls, and draws the grid in Sun's
 * console font (Gallant 12x22) a picture line at a time, centred.
 *
 * Platform independent; the picture is RGB565.
 */
#include <stdbool.h>
#include <stdint.h>

#define TERM_COLS       80
#define TERM_ROWS       34
#define TERM_CELL_W     12
#define TERM_CELL_H     22

typedef struct {
    uint8_t cell[TERM_ROWS][TERM_COLS];
    int cx, cy;                     /* the cursor */
    int esc;                        /* 0, 1 after ESC, 2 in a CSI sequence */
    int param[8], nparam;
    uint32_t version;               /* moves on whenever what's drawn changes */
    int origin_x, origin_y;         /* the grid's top left in the picture */
    int pic_w, pic_h;
    uint16_t fg, bg;                /* RGB565 */
} term_t;

extern const uint16_t term_gallant12x22[256 * TERM_CELL_H];

/* A clear terminal for a picture of pic_w x pic_h, its colours */
void term_init(term_t *t, int pic_w, int pic_h, uint16_t fg, uint16_t bg);
void term_clear(term_t *t);
/* A character from the line */
void term_put(term_t *t, uint8_t c);
/* Picture line y (pic_w pixels) */
void term_render_line(const term_t *t, int y, uint16_t *dst);

static inline uint32_t term_signature(const term_t *t)
{
    return t->version;
}

/* A key typed on the host's keyboard as the terminal sends it: HID usage
 * (US layout), shift and control held; the bytes into out (up to 4),
 * their number (0: none)
 */
int term_key(uint8_t usage, bool shift, bool ctrl, uint8_t out[4]);

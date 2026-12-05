/* The terminal: text, control characters, scrolling, the ANSI subset, the
 * picture's pixels, the keyboard's bytes.  build/term_test */
#include <stdio.h>
#include <string.h>
#include "term.h"

static int s_checks, s_failed;
static void check(int ok, const char *what) { s_checks++; if (!ok) { s_failed++; printf("  FAILED: %s\n", what); } }
static void puts_(term_t *t, const char *s) { while (*s) term_put(t, (uint8_t)*s++); }
static int row_is(const term_t *t, int r, const char *s)
{
    char buf[TERM_COLS + 1];
    memcpy(buf, t->cell[r], TERM_COLS); buf[TERM_COLS] = 0;
    for (int i = TERM_COLS - 1; i >= 0 && buf[i] == ' '; i--) buf[i] = 0;
    return !strcmp(buf, s);
}

int main(void)
{
    static term_t t;
    term_init(&t, 1152, 900, 0xFFFF, 0x0000);
    check(t.origin_x == 96 && t.origin_y == 76, "80 x 34 cells of 12 x 22 centred in 1152 x 900");
    puts_(&t, "ok \r\nAB\bC\tD");
    check(row_is(&t, 0, "ok") && row_is(&t, 1, "AC      D"), "CR LF, backspace, tab");
    uint32_t v = term_signature(&t);
    term_put(&t, 'x');
    check(term_signature(&t) != v, "the signature moves with a character");
    for (int i = 0; i < 40; i++) { char line[16]; snprintf(line, sizeof(line), "\r\nline %d", i); puts_(&t, line); }
    check(row_is(&t, TERM_ROWS - 1, "line 39") && row_is(&t, 0, "line 6"), "scrolling keeps the last 34 rows");
    puts_(&t, "\x1b[2J\x1b[5;10Hhere\x1b[1;1H\x1b[K");
    check(row_is(&t, 4, "         here") && t.cy == 0 && t.cx == 0, "ESC[2J, ESC[row;colH");
    puts_(&t, "\x1b[3B\x1b[2Cz\x1b[0m");
    check(row_is(&t, 3, "  z"), "cursor down and right, m ignored");
    term_clear(&t);
    puts_(&t, "A");
    uint16_t line[1152];
    term_render_line(&t, 76 + 3, line);                     /* the 'A''s 4th line: its apex (0x0600) */
    int lit = 0;
    for (int x = 96; x < 108; x++) lit += line[x] == 0xFFFF;
    check(lit == 2 && line[0] == 0 && line[1151] == 0, "a glyph line drawn in the cell, the border background");
    term_render_line(&t, 10, line);
    check(line[600] == 0, "above the grid: background");
    uint8_t out[4];
    check(term_key(0x04, false, false, out) == 1 && out[0] == 'a', "a");
    check(term_key(0x04, true, false, out) == 1 && out[0] == 'A', "shift a");
    check(term_key(0x06, false, true, out) == 1 && out[0] == 3, "ctrl c");
    check(term_key(0x28, false, false, out) == 1 && out[0] == '\r', "Return");
    check(term_key(0x1F, true, false, out) == 1 && out[0] == '@', "shift 2");
    check(term_key(0x52, false, false, out) == 3 && out[2] == 'A', "up: ESC [ A");
    check(term_key(0xE1, false, false, out) == 0, "a modifier alone: nothing");
    printf("term   %d checks, %d failed\n", s_checks, s_failed);
    return s_failed != 0;
}

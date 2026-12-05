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
    /* SunOS 4.1.4 after a root login with TERM vt100: its init string,
     * then the shell's lines scroll inside rows 1-24, rows 25-34 kept
     */
    term_clear(&t);
    for (int i = 0; i < TERM_ROWS; i++) { char l[16]; snprintf(l, sizeof(l), "%sold %d", i ? "\r\n" : "", i); puts_(&t, l); }
    puts_(&t, "\x1b[1;24r\x1b[24;1H\r\x1b[Kss1# ");
    check(t.top == 0 && t.bottom == 23 && t.cy == 23 && row_is(&t, 23, "ss1#"), "ESC[1;24r ESC[24;1H: row 24");
    puts_(&t, "\r\nnext");
    check(row_is(&t, 23, "next") && row_is(&t, 22, "ss1#") && row_is(&t, 0, "old 1") && row_is(&t, 30, "old 30"),
          "a line feed at the margin scrolls rows 1-24 alone");
    puts_(&t, "\x1b[7m\x1b[s");
    check(t.top == 0 && t.bottom == TERM_ROWS - 1 && t.cur_attr == 0 && t.cy == 23, "ESC[s (Sun's reset): the region and attributes, the cursor stays");
    puts_(&t, "\x1b[1;24r\x1b[r");
    check(t.top == 0 && t.bottom == TERM_ROWS - 1 && t.cy == 0, "ESC[r: the whole screen, cursor home");
    /* Reverse index at the top margin scrolls down */
    term_clear(&t);
    puts_(&t, "one\r\ntwo\x1b[1;1H\x1bMzero");
    check(row_is(&t, 0, "zero") && row_is(&t, 1, "one") && row_is(&t, 2, "two"), "ESC M at the top inserts a row");
    /* Insert and delete lines inside the region */
    term_clear(&t);
    puts_(&t, "a\r\nb\r\nc\r\nd\x1b[1;3r\x1b[2;1H\x1b[L");
    check(row_is(&t, 0, "a") && row_is(&t, 1, "") && row_is(&t, 2, "b") && row_is(&t, 3, "d"), "ESC[L: c pushed out of the region, d stays");
    puts_(&t, "\x1b[1;1H\x1b[2M");
    check(row_is(&t, 0, "b") && row_is(&t, 1, "") && row_is(&t, 2, "") && row_is(&t, 3, "d"), "ESC[2M inside the region");
    /* Insert, delete and erase characters */
    term_clear(&t);
    puts_(&t, "abcdef\x1b[1;3H\x1b[2@XY");
    check(row_is(&t, 0, "abXYcdef"), "ESC[2@ opens room");
    puts_(&t, "\x1b[1;2H\x1b[3P");
    check(row_is(&t, 0, "acdef"), "ESC[3P closes it");
    puts_(&t, "\x1b[1;1H\x1b[2X");
    check(row_is(&t, 0, "  def"), "ESC[2X blanks two");
    /* Attributes: reverse video drawn swapped, cleared by ESC[m */
    term_clear(&t);
    puts_(&t, "\x1b[7m \x1b[m ");
    check(t.attr[0][0] == TERM_REVERSE && t.attr[0][1] == 0, "SGR 7, then 0");
    term_render_line(&t, 76 + 5, line);
    check(line[96] == 0xFFFF && line[96 + 12] == 0, "a reverse space is lit, a plain one isn't");
    term_clear(&t);
    puts_(&t, "\x1b[7mA");
    term_render_line(&t, 76 + 3, line);                     /* the A's apex: two pixels of the glyph */
    int dark = 0, bright = 0;
    for (int x = 96; x < 108; x++) {
        dark += line[x] == 0;
        bright += line[x] == 0xFFFF;
    }
    check(dark == 2 && bright == 10, "a reverse A: its strokes dark on a lit cell");
    /* Save and restore, the cursor's visibility */
    puts_(&t, "\x1b[5;7H\x1b" "7\x1b[1;1H\x1b" "8");
    check(t.cy == 4 && t.cx == 6, "ESC 7 / ESC 8");
    puts_(&t, "\x1b[?25l");
    check(t.cursor_hidden, "ESC[?25l hides the cursor");
    puts_(&t, "\x1b[?25h\x1b[3G\x1b[2d");
    check(!t.cursor_hidden && t.cx == 2 && t.cy == 1, "ESC[?25h, ESC[3G, ESC[2d");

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

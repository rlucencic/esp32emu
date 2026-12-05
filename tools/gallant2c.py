"""NetBSD's Gallant 12x22 (sys/dev/wsfont/gallant12x22.h, BSD licence: Sun's
console font) into components/term/gallant12x22.c: each glyph's 22 rows as
16-bit words, bit 15 the leftmost of its 12 pixels.

    python3 -I tools/gallant2c.py gallant12x22.h > components/term/gallant12x22.c

(esp32emu's tools/: the font of components/term, the serial terminal esp32sun
and esp32sgi draw on the screen)
"""
import re
import sys

src = open(sys.argv[1], encoding="latin-1").read()
notice = src[src.index("/*", src.index("$NetBSD")):src.index("*/", src.index("Copyright")) + 2]
data = src[src.index("gallant12x22_data[] = {"):]
data = data[:data.index("};")]
octets = [int(h, 16) for h in re.findall(r"0x([0-9a-fA-F]{2})", data)]
assert len(octets) == 256 * 22 * 2, len(octets)
rows = [octets[i] << 8 | octets[i + 1] for i in range(0, len(octets), 2)]
print("/*\n * Gallant 12x22, Sun's console font, from NetBSD's sys/dev/wsfont/gallant12x22.h")
print(" * (tools/gallant2c.py): 256 glyphs of 22 rows, bit 15 the leftmost pixel.\n * Its licence:\n */")
print(notice)
print('\n#include "term.h"\n')
print("const uint16_t term_gallant12x22[256 * 22] = {")
for g in range(256):
    glyph = rows[g * 22:(g + 1) * 22]
    print("    " + ", ".join("0x%04X" % r for r in glyph) + ",   /* %d */" % g)
print("};")

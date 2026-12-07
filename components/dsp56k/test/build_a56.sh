#!/bin/sh
# Builds a56 (Quinn C. Jensen's DSP56001 assembler, 1990-92: "Permission to
# use, copy, modify, distribute, and sell this software ... without fee") from
# the Dr. BuB BBS archive (bitsavers' components/motorola/56000/56K_BBS/
# asm56.zip) into build/a56. Its source isn't in git. The 1992 lexer is
# regenerated with flex (the archive's gram.c and tok_tab.c kept); `inline`
# (a variable there) renamed.
set -e
ZIP=${A56_ZIP:-$HOME/Development/sgi-dl/2026-12-07/dsp56001/56k_bbs_asm56.zip}
OUT=$(cd "$(dirname "$0")" && pwd)/build
SRC=$OUT/a56-src
rm -rf "$SRC"
mkdir -p "$SRC/zip"
unzip -q -o "$ZIP" -d "$SRC/zip"
chmod -R u+rw "$SRC/zip"
for f in "$SRC"/zip/ASM56/*; do
    b=$(basename "$f" | tr A-Z a-z)
    tr -d '\r' < "$f" > "$SRC/$b"
done
cd "$SRC"
printf '#include <stdio.h>\nextern FILE *yyin;\n' > pre.h
flex -l -o lexyy.c a56.l 2>/dev/null
cc -w -std=gnu89 -fcommon -Dinline=a56_inline -include pre.h -o "$OUT/a56" main.c gram.c lex.c tok_tab.c subs.c
echo "built $OUT/a56"

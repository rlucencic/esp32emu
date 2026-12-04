#!/usr/bin/env python3
"""The console's heap trace (h, heap_watch.c) with its call stacks named.

    heap_decode.py CONSOLE.txt ELF ADDR2LINE

CONSOLE.txt is what the console printed (sd_soak.py --console keeps it),
ELF the measurement build's, ADDR2LINE the chip's: xtensa-esp32s3-elf-addr2line
for the MaTouch, riscv32-esp-elf-addr2line for the Tab5 (under
~/.espressif/tools). Prints each HEAPCOPY line, then each group, most bytes
first: "<bytes> B <count> x <size>" and its callers, innermost first
("a < b": a inlined into b).
"""
import subprocess
import sys


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        return 1
    text = open(sys.argv[1], "rb").read().decode(errors="replace")
    elf, a2l = sys.argv[2], sys.argv[3]
    names = {}

    def name(addr):
        if addr not in names:
            out = subprocess.run([a2l, "-pfiC", "-e", elf, addr], capture_output=True, text=True).stdout
            parts = []
            for line in out.strip().splitlines():
                fn, _, loc = line.replace("(inlined by) ", "").strip().partition(" at ")
                parts.append(f"{fn} ({loc.rsplit('/', 1)[-1]})")
            names[addr] = " < ".join(parts)
        return names[addr]

    for line in text.splitlines():
        line = line[line.find("HEAP"):] if "HEAP" in line else line
        if line.startswith(("HEAPCOPY", "HEAPOK", "HEAPERR")):
            print(line)
        elif line.startswith("HEAPGRP"):
            f = line.split()
            print(f"{f[1]:>6} B {f[2]:>3} x {f[3]:>5}")
            for a in f[4:]:
                print(f"        {name(a)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

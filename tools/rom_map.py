#!/usr/bin/env python3
"""The ESP32-P4's ROM functions where a chip's own ROM has them, for the profiler.

  rom_map.py ROM.bin ROM_ELF > esp32p4_rev100_rom.txt

ROM.bin: the chip's ROM read from 0x4FC00000 (OpenOCD on the board's USB, the
machine left running:
  openocd -f board/esp32p4-builtin.cfg -c init \
          -c "dump_image ROM.bin 0x4fc00000 0x20000" -c shutdown).
ROM_ELF: ESP-IDF's esp-rom-elfs image of the same family (esp32p4_rev0_rom.elf),
for the names of its jump table.

The P4's ROM starts with a table of jumps at fixed addresses (`__call_<name>`:
ESP-IDF's esp32p4.rom*.ld name those addresses), and only the table stays put
from one ROM to the next. The Tab5's chip (v1.0) has a ROM of its own, which
matches neither image ESP-IDF ships (rev0, rev300): named by rev0's symbols,
its ets_delay_us looked like ets_ds_enable (2026-12-08). Each table entry is
read here as the chip's ROM has it: "address name" lines, by address. Static
functions aren't in the table: a sample in one counts for the function before.
"""
import glob
import os
import subprocess
import sys

BASE = 0x4FC00000


def jal_target(rom, addr):
    """Where the `j` at addr goes, or None if it isn't one"""
    w = int.from_bytes(rom[addr - BASE:addr - BASE + 4], "little")
    if w & 0x7F != 0x6F or (w >> 7) & 0x1F != 0:
        return None
    imm = (((w >> 31) & 1) << 20) | (((w >> 12) & 0xFF) << 12) | (((w >> 20) & 1) << 11) | (((w >> 21) & 0x3FF) << 1)
    if imm & (1 << 20):
        imm -= 1 << 21
    return addr + imm


def find_nm():
    """ESP-IDF's RISC-V nm (on PATH, or the newest under ~/.espressif)"""
    for d in os.environ.get("PATH", "").split(os.pathsep):
        p = os.path.join(d, "riscv32-esp-elf-nm")
        if os.access(p, os.X_OK):
            return p
    tools = os.environ.get("IDF_TOOLS_PATH", os.path.expanduser("~/.espressif"))
    found = sorted(glob.glob(os.path.join(tools, "tools/riscv32-esp-elf/*/riscv32-esp-elf/bin/riscv32-esp-elf-nm")),
                   key=os.path.getmtime)
    if not found:
        sys.exit("no riscv32-esp-elf-nm: run with the ESP-IDF environment")
    return found[-1]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    rom = open(sys.argv[1], "rb").read()
    out = subprocess.run([find_nm(), "--defined-only", sys.argv[2]],
                         capture_output=True, text=True, check=True).stdout
    funcs = {}
    for line in out.splitlines():
        f = line.split()
        if len(f) == 3 and f[2].startswith("__call_"):
            target = jal_target(rom, int(f[0], 16))
            if target is not None and BASE <= target < BASE + len(rom):
                funcs.setdefault(target, f[2][len("__call_"):])
    if not funcs:
        sys.exit("no jump table found: is this the P4's ROM from 0x4FC00000?")
    for addr in sorted(funcs):
        print("%08x %s" % (addr, funcs[addr]))


if __name__ == "__main__":
    main()

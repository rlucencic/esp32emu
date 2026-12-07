# DSP56001 core tests (dsp56k.h): cases.c (the bootstrap ROM, interrupts,
# peripherals), programs.py (assembled programs, exact
# results), roundtrip.py (the decoder and disassembler against a56). a56
# (Quinn C. Jensen's assembler) is built from its archive by build_a56.sh.
CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -std=c11
PYTHON ?= python3
SRC = ../dsp56k.c ../dsp56k_dis.c ../dsp56k_rom.c

all: build/dsprun build/cases build/a56

build/cases: cases.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ cases.c $(SRC)

build/dsprun: dsprun.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ dsprun.c $(SRC)

build/a56:
	./build_a56.sh

test: all
	./build/cases
	$(PYTHON) -I programs.py
	$(PYTHON) -I roundtrip.py

clean:
	rm -rf build

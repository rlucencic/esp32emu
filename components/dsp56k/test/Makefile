# DSP56001 core tests (dsp56k.h): cases.c (the bootstrap ROM, interrupts,
# peripherals), runcheck.c (dsp56k_run()'s short way against dsp56k_step():
# random programs and outside events, the same state), insncheck.c (each
# word's decoded form against execute(), word by word), bench.c (make bench:
# dsp56k_bench.h's two loads, ns an instruction), programs.py (assembled programs, exact
# results), roundtrip.py (the decoder and disassembler against a56). a56
# (Quinn C. Jensen's assembler) is built from its archive by build_a56.sh.
# diff_sim.py (make diff): random programs against Motorola's SIM56000
# through the oracle at $SIM56_ORACLE (DOSBox and Motorola's tools: not in
# the repository, oracle/setup_oracle.sh <folder> fetches them there; without
# them it says so and passes).
CC ?= cc
CFLAGS ?= -O2 -g -Wall -Wextra -std=c11
PYTHON ?= python3
SRC = ../dsp56k.c ../dsp56k_dis.c ../dsp56k_rom.c
BENCH = ../dsp56k_bench.c

all: build/dsprun build/cases build/runcheck build/insncheck build/a56

build/cases: cases.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ cases.c $(SRC)

build/runcheck: runcheck.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ runcheck.c $(SRC)

build/insncheck: insncheck.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ insncheck.c $(SRC)

build/dsprun: dsprun.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ dsprun.c $(SRC)

build/a56:
	./build_a56.sh

test: all
	./build/cases
	./build/runcheck
	./build/insncheck
	$(PYTHON) -I programs.py
	$(PYTHON) -I roundtrip.py

build/bench: bench.c $(SRC) $(BENCH) ../include/dsp56k.h ../include/dsp56k_bench.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ bench.c $(SRC) $(BENCH)

bench: build/bench
	./build/bench $(or $(MS),2000)

diff: build/dsprun
	$(PYTHON) -I diff_sim.py -n $(or $(N),2000) --seed $(or $(SEED),1)

clean:
	rm -rf build

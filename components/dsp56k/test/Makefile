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

# The translator's builds (dsp56k_jit.c): its code run by rvjit's simulator,
# which needs every address in 32 bits (not position independent)
JIT = -DDSP56K_JIT -I../../rvjit/include -fno-pie -no-pie
RVSIM = ../../rvjit/host/rvsim.c

all: build/dsprun build/cases build/runcheck build/insncheck build/runcheck_jit build/insncheck_jit build/a56

build/cases: cases.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ cases.c $(SRC)

build/runcheck: runcheck.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ runcheck.c $(SRC)

build/insncheck: insncheck.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ insncheck.c $(SRC)

build/runcheck_jit: runcheck.c $(SRC) ../dsp56k_jit.c ../include/dsp56k.h ../../rvjit/include/rv.h $(RVSIM)
	@mkdir -p build
	$(CC) $(CFLAGS) $(JIT) -I../include -o $@ runcheck.c $(SRC) $(RVSIM)

build/insncheck_jit: insncheck.c $(SRC) ../dsp56k_jit.c ../include/dsp56k.h ../../rvjit/include/rv.h $(RVSIM)
	@mkdir -p build
	$(CC) $(CFLAGS) $(JIT) -I../include -o $@ insncheck.c $(SRC) $(RVSIM)

build/dsprun: dsprun.c $(SRC) ../include/dsp56k.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ dsprun.c $(SRC)

build/a56:
	./build_a56.sh

test: all
	./build/cases
	./build/runcheck
	./build/insncheck
	./build/runcheck_jit
	./build/insncheck_jit
	$(PYTHON) -I programs.py
	$(PYTHON) -I roundtrip.py

build/bench: bench.c $(SRC) $(BENCH) ../include/dsp56k.h ../include/dsp56k_bench.h
	@mkdir -p build
	$(CC) $(CFLAGS) -I../include -o $@ bench.c $(SRC) $(BENCH)

build/bench_jit: bench.c $(SRC) $(BENCH) ../dsp56k_jit.c ../include/dsp56k.h ../include/dsp56k_bench.h $(RVSIM)
	@mkdir -p build
	$(CC) $(CFLAGS) $(JIT) -I../include -o $@ bench.c $(SRC) $(BENCH) $(RVSIM)

bench: build/bench build/bench_jit
	./build/bench $(or $(MS),2000)
	./build/bench_jit $(or $(MS),2000)

diff: build/dsprun
	$(PYTHON) -I diff_sim.py -n $(or $(N),2000) --seed $(or $(SEED),1)

clean:
	rm -rf build

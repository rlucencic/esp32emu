# Motorola DSP56001 core (see include/dsp56k.h): the SGI Indigo's audio DSP,
# later the Atari Falcon's; platform independent
# No linker fragment: the code stays in flash (on the Tab5, PSRAM through
# the caches) but dsp56k_step() and dsp56k_run() (DSP56K_HOT). The whole
# object (~23 KB) doesn't fit esp32sgi's Tab5 link; its hot functions by
# name (~19 KB: execute, alu, arbitrate, ...) did, and made no difference:
# IRIX idle at 73-80% of real time either way, hdsp.lod's idle round
# being per-step overhead the caches hold (2026-12-08). A machine maps
# them noflash in a fragment of its own only if its profile says so
idf_component_register(SRCS "dsp56k.c" "dsp56k_dis.c" "dsp56k_rom.c"
                       INCLUDE_DIRS "include")

# Runs in the emulation loop: jump tables for the instruction switches (the
# IDF turns them off for code that may run with the flash cache disabled;
# the emulation task never does: flash writes stall it)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -fjump-tables -ftree-switch-conversion)

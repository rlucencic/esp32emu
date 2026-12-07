# Motorola DSP56001 core (see include/dsp56k.h): the SGI Indigo's audio DSP,
# later the Atari Falcon's; platform independent
# No linker fragment: the code stays in flash (on the Tab5, PSRAM through
# the caches). In internal RAM (dsp56k, dsp56k_rom noflash: ~23 KB)
# esp32sgi's Tab5 build was 1513 bytes short (2026-12-07); a machine with
# room maps libdsp56k.a's objects noflash in a fragment of its own, after
# profiling what the DSP costs it
idf_component_register(SRCS "dsp56k.c" "dsp56k_dis.c" "dsp56k_rom.c"
                       INCLUDE_DIRS "include")

# Runs in the emulation loop: jump tables for the instruction switches (the
# IDF turns them off for code that may run with the flash cache disabled;
# the emulation task never does: flash writes stall it)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -fjump-tables -ftree-switch-conversion)

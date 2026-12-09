# Motorola DSP56001 core (see include/dsp56k.h): the SGI Indigo's audio DSP,
# later the Atari Falcon's; platform independent
# No linker fragment: the code stays in flash (on the Tab5, PSRAM through
# the caches). Its hot functions in internal RAM made no difference to
# esp32sgi's Tab5 (IRIX idle at 73-80% of real time either way, 2026-12-08:
# a small loop the caches hold); dsp56k_step() and dsp56k_run(), there
# before, went to flash as the instructions' code was inlined into them.
# A machine maps them noflash in a fragment of its own only if its profile
# says so
idf_component_register(SRCS "dsp56k.c" "dsp56k_dis.c" "dsp56k_rom.c" "dsp56k_bench.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES rvjit esp_mm)

# The translator (dsp56k_jit.c, included by dsp56k.c): RISC-V, so the P4's
# builds (a machine turns it on: dsp56k_jit_init())
if(CONFIG_IDF_TARGET_ESP32P4)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE DSP56K_JIT)
endif()

# Runs in the emulation loop: jump tables for the instruction switches (the
# IDF turns them off for code that may run with the flash cache disabled;
# the emulation task never does: flash writes stall it)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -fjump-tables -ftree-switch-conversion)

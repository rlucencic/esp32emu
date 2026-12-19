# The Western Digital WD33C93A SCSI bus interface controller, as an initiator
# on esp32emu's SCSI targets (include/wd33c93.h): esp32sgi's IRIS Indigo
# (its HPC1's SCSI) and esp32arc's Acorn SCSI expansion card (the desktop's
# A540); platform independent. Moved from esp32sgi on 2026-12-19
idf_component_register(SRCS "wd33c93.c"
                       INCLUDE_DIRS "include"
                       REQUIRES scsi)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)

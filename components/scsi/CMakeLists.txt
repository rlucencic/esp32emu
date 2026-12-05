# SCSI targets (a disk, a CD-ROM, a removable drive) for the machines' host
# adapters: platform independent; tests in test/
# Not in internal RAM: it moves blocks, not instructions, and internal RAM is
# the runtime's (esp32sgi at 3% with the presenter's strips crowded out)
idf_component_register(SRCS "scsi.c"
                       INCLUDE_DIRS "include")

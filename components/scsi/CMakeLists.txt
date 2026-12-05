# SCSI targets (a disk, a CD-ROM, a removable drive) for the machines' host
# adapters: platform independent; tests in test/
idf_component_register(SRCS "scsi.c"
                       INCLUDE_DIRS "include"
                       LDFRAGMENTS linker.lf)

# The SCSI targets' test (make -C components/scsi/test test)
SCSI_DIR := ..
BUILD    := build
CFLAGS   := -O2 -g -Wall -Wextra -I$(SCSI_DIR)/include

all: $(BUILD)/scsi_test

$(BUILD)/scsi_test: scsi_test.c $(SCSI_DIR)/scsi.c $(SCSI_DIR)/include/scsi.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) scsi_test.c $(SCSI_DIR)/scsi.c -o $@

test: all
	$(BUILD)/scsi_test

clean:
	rm -rf $(BUILD)

.PHONY: all test clean

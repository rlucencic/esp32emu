# The terminal's test (make -C components/term/test test)
TERM_DIR := ..
BUILD    := build
CFLAGS   := -O2 -g -Wall -Wextra -I$(TERM_DIR)/include

all: $(BUILD)/term_test

$(BUILD)/term_test: term_test.c $(TERM_DIR)/term.c $(TERM_DIR)/gallant12x22.c $(TERM_DIR)/include/term.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) term_test.c $(TERM_DIR)/term.c $(TERM_DIR)/gallant12x22.c -o $@

test: all
	$(BUILD)/term_test

clean:
	rm -rf $(BUILD)

.PHONY: all test clean

# usernet's tests on the PC (make -C components/usernet/test test): a guest
# made of frames, the host's side real sockets on 127.0.0.1
BUILD   := build
CFLAGS  := -O2 -g -Wall -Wextra -I../include

all: $(BUILD)/usernet_test

$(BUILD)/usernet_test: usernet_test.c ../usernet.c ../include/usernet.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) usernet_test.c ../usernet.c -o $@

test: all
	$(BUILD)/usernet_test

clean:
	rm -rf $(BUILD)

.PHONY: all test clean

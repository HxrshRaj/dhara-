CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -pthread -O2
LDFLAGS = -pthread

all: stress_test

stress_test: stress_test.o ringbuffer.o
	$(CC) $(LDFLAGS) -o $@ $^

stress_test.o: stress_test.c ringbuffer.h
	$(CC) $(CFLAGS) -c -o $@ stress_test.c

ringbuffer.o: ringbuffer.c ringbuffer.h
	$(CC) $(CFLAGS) -c -o $@ ringbuffer.c

# ---------------------------------------------------------------------------
# /dev/dhara: user-space tools, kernel module and tests (Linux only)
# ---------------------------------------------------------------------------
TOOLS = tools/dhara_ctl tools/dhara_stress
TOOLS_CFLAGS = -std=gnu11 -Wall -Wextra -Werror -O2 -pthread
ifeq ($(STATIC),1)
TOOLS_LDFLAGS = -static -pthread
else
TOOLS_LDFLAGS = -pthread
endif

tools: $(TOOLS)

tools/%: tools/%.c tools/dhara_common.h include/dhara_ioctl.h
	$(CC) $(TOOLS_CFLAGS) -o $@ $< $(TOOLS_LDFLAGS)

# Build the module against the running kernel (or KDIR=...).
module:
	$(MAKE) -C kernel

# User-space test: the original pthread ring buffer stress test.
test: stress_test
	./stress_test

# Full driver test inside QEMU (never touches the host kernel).
qemu-test:
	scripts/qemu_test.sh

clean:
	rm -f stress_test *.o $(TOOLS)
	-$(MAKE) -C kernel clean 2>/dev/null

.PHONY: all clean tools module test qemu-test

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

clean:
	rm -f stress_test *.o

.PHONY: all clean

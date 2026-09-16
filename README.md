# RingBuffer

A thread-safe, fixed-size circular ring buffer in pure C11 (no C++, no
STL), conceptually similar to how a NIC's hardware RX/TX descriptor ring
works: producers write "packets" into fixed slots, consumers drain them,
and the ring wraps around — all under real concurrent load from multiple
threads.

## Design

- `ringbuffer_t` holds a fixed-size array of `packet_t` slots (a small
  struct with a `uint64_t id` and a 32-byte payload), plus `head`/`tail`/
  `count` indices.
- Synchronization is a single `pthread_mutex_t` guarding the indices, with
  two `pthread_cond_t` condition variables (`not_full`, `not_empty`) used
  to block producers/consumers instead of busy-waiting.
- **`ringbuffer_push` blocks** while the ring is full, until a slot frees
  up.
- **`ringbuffer_pop` blocks** while the ring is empty, until a packet
  arrives.
- `ringbuffer_destroy` sets a `shutdown` flag and broadcasts both
  condition variables so any thread still blocked in push/pop wakes up
  and returns `false` instead of hanging forever. It should be called
  only after producer/consumer threads have been joined (or you don't
  care about further pushes/pops).

## Files

- `ringbuffer.h` / `ringbuffer.c` — the library.
- `stress_test.c` — concurrent correctness test (see below).
- `Makefile` — builds `stress_test` with `-Wall -Wextra -pthread`.

## Build & run

```
make
./stress_test
```

## Stress test

`stress_test` spins up **4 producer threads and 2 consumer threads** all
hammering one shared `ringbuffer_t` (capacity 64 slots) at once.

- Producers collectively push **100,000 packets**, each claiming a unique
  sequence id from a shared atomic counter. Each packet's 32-byte payload
  is filled with a value deterministically derived from its id
  (`(id * 2654435761 + i * 40503) & 0xFF` per byte).
- Consumers collectively pop exactly 100,000 packets (each consumer
  atomically reserves a "pop slot" up front so no consumer ever blocks
  waiting for a packet that will never come).
- For every popped packet the consumer **recomputes the expected payload
  from the id and compares it byte-for-byte** — this is what proves a
  read wasn't torn or corrupted by concurrent access, not just "the
  program didn't crash".
- A `seen[id]` bitmap (one atomic byte per id) is used to detect
  duplicate delivery of the same packet.
- At the end the test asserts: `total pushed == total popped == unique
  ids seen`, and `corrupted == 0`, `duplicates == 0`.

### Verification results

Built with `gcc -std=c11 -Wall -Wextra -pthread -O2` — **zero warnings**.

Ran `./stress_test` **3 times** back to back:

```
=== RUN 1 ===              === RUN 2 ===              === RUN 3 ===
packets pushed:   100000   packets pushed:   100000   packets pushed:   100000
packets popped:   100000   packets popped:   100000   packets popped:   100000
unique ids seen:  100000   unique ids seen:  100000   unique ids seen:  100000
corrupted:        0        corrupted:        0        corrupted:        0
duplicates:       0        duplicates:       0        duplicates:       0
STRESS TEST PASSED         STRESS TEST PASSED         STRESS TEST PASSED
```

All three runs: **100,000 packets pushed, 100,000 popped, 0 corrupted, 0
duplicated, 0 lost**, clean exit each time (no crash, no deadlock).

As an extra check beyond the plain runs above, the same test was also
rebuilt with `-fsanitize=thread` (ThreadSanitizer) and run 3 additional
times; TSan reported **no data races** on any run.

No race condition or correctness bug was found during this verification
pass — the mutex + condition-variable design held up cleanly under load.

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

---

# Part 2 — `/dev/dhara`: the ring buffer as a Linux kernel driver

The same descriptor-ring idea, moved into the kernel as a character
device. User space reads and writes fixed 40-byte packets
(`struct dhara_packet`: 64-bit id + 32-byte payload, identical layout to
`packet_t`), and the kernel keeps the ring.

```mermaid
flowchart LR
    subgraph US["User space"]
        CTL["tools/dhara_ctl<br/>stats · reset · read · write"]
        ST["tools/dhara_stress<br/>4 writers · 2 readers"]
    end
    subgraph K["Kernel — dhara.ko"]
        FOPS["file_operations<br/>open · release · read · write<br/>poll · unlocked_ioctl"]
        RING["ring of struct dhara_packet<br/>head / tail / count<br/>guarded by struct mutex"]
        WQ["wait queues<br/>read_wq (empty) · write_wq (full)"]
        SYS["sysfs<br/>/sys/class/dhara/dhara/*"]
    end
    CTL -- "ioctl(GET_STATS / RESET / GET_CAPACITY)" --> FOPS
    ST -- "write(2) → copy_from_user" --> FOPS
    FOPS -- "read(2) ← copy_to_user" --> ST
    FOPS <--> RING
    FOPS -. "sleep / wake_up_interruptible" .-> WQ
    RING --> SYS
```

## Files

| Path | What it is |
|---|---|
| `kernel/dhara_drv.c` | the driver |
| `kernel/Kbuild`, `kernel/Makefile` | out-of-tree module build (`make -C kernel`) |
| `include/dhara_ioctl.h` | ABI shared by kernel and user space (packet layout, stats struct, ioctl numbers) |
| `tools/dhara_ctl.c` | command-line tool for the ioctls and for reading/writing packets |
| `tools/dhara_stress.c` | functional checks + 4-writer / 2-reader stress test against `/dev/dhara` |
| `scripts/qemu_test.sh` | builds, boots, loads, stress-tests and unloads the module inside QEMU |

## Driver design

- **Registration:** `alloc_chrdev_region` → `cdev_init`/`cdev_add` →
  `class_create` → `device_create_with_groups` (which also creates the
  sysfs attributes and, with devtmpfs/udev, `/dev/dhara`). `module_exit`
  undoes it in reverse; `module_init` unwinds with `goto` labels on any
  failure.
- **Locking:** one `struct mutex` guards `head`/`tail`/`count` and the
  counters. It is held across `copy_to_user`/`copy_from_user`, which can
  fault and sleep, so a spinlock would be wrong here.
- **Blocking:** readers sleep on `read_wq` while the ring is empty, writers
  on `write_wq` while it is full (`wait_event_interruptible`, so signals
  return `-ERESTARTSYS`). The lock is dropped before sleeping and the
  condition is re-checked after re-taking it.
- **`O_NONBLOCK`:** returns `-EAGAIN` instead of sleeping.
- **Packet framing:** a `read`/`write` length must be a non-zero multiple
  of 40 bytes (`-EINVAL` otherwise). One call moves as many packets as are
  available / fit (at least one), like a pipe — so a large write can be a
  *short* write, which `dhara_stress` handles and counts.
- **Fault handling:** if `copy_to_user` fails nothing is consumed
  (`-EFAULT`); if the second half of a wrapped copy fails only the first
  half is delivered. Writes only advance `tail` over slots that were fully
  copied in.
- **`poll`:** `EPOLLIN | EPOLLRDNORM` when a packet is queued,
  `EPOLLOUT | EPOLLWRNORM` when a slot is free.
- **Module parameter:** `capacity` (packets, 1..65536, default 64), e.g.
  `insmod dhara.ko capacity=16`. Out-of-range values fail the load with
  `-EINVAL`.
- **Logging:** `pr_info` on load, reset and unload (with totals);
  `pr_err` on each failure path.

## ioctl reference (`include/dhara_ioctl.h`)

| Command | Direction / argument | Effect |
|---|---|---|
| `DHARA_IOC_GET_STATS` | `_IOR('D', 1, struct dhara_stats)` | copies out all counters (below) |
| `DHARA_IOC_RESET` | `_IO('D', 2)` | drops every queued packet, zeroes the counters, wakes blocked writers |
| `DHARA_IOC_GET_CAPACITY` | `_IOR('D', 3, __u32)` | ring size in packets |
| anything else | | `-ENOTTY` |

`struct dhara_stats`: `packets_written`, `packets_read`, `write_waits`,
`read_waits` (times a caller slept), `write_eagain`, `read_eagain`
(non-blocking refusals), `capacity`, `count`, `high_watermark`,
`open_count`. The struct has no pointers or `long`s, so the same layout
works for 32-bit callers (`compat_ptr_ioctl`).

The same counters are readable without a tool under
`/sys/class/dhara/dhara/`: `capacity`, `count`, `high_watermark`,
`packets_written`, `packets_read`, `write_waits`, `read_waits`,
`write_eagain`, `read_eagain`.

## Build, load and use

On a Linux machine with headers for the running kernel
(`linux-headers-$(uname -r)`):

```
make -C kernel                       # builds kernel/dhara.ko
make tools                           # builds tools/dhara_ctl, tools/dhara_stress
sudo insmod kernel/dhara.ko capacity=64
sudo tools/dhara_ctl write 3 100     # packets with ids 100..102
sudo tools/dhara_ctl read 3
sudo tools/dhara_ctl stats
sudo tools/dhara_stress              # functional + concurrent test
cat /sys/class/dhara/dhara/high_watermark
sudo rmmod dhara
```

`/dev/dhara` is created `root`-only (0600) by devtmpfs; add a udev rule
if non-root users should open it.

## Testing in QEMU (no host kernel involved)

```
sudo apt-get install build-essential qemu-system-x86 busybox-static cpio kmod file
scripts/qemu_test.sh          # or: make qemu-test
```

The script `apt-get download`s a stock Ubuntu `linux-image-unsigned-*-generic`
kernel and its headers and **unpacks** them under `.qemu/` (nothing is
installed), builds the module against those headers with `-Werror`, builds
static `dhara_ctl`/`dhara_stress`, packs them with busybox into an
initramfs, and boots QEMU (KVM when `/dev/kvm` is usable, TCG otherwise).
The guest `init`:

1. checks that `insmod dhara.ko capacity=0` is rejected;
2. for `capacity=64` and then `capacity=16`: `insmod`, checks `/dev/dhara`
   and sysfs, runs a `dhara_ctl` smoke test and `dhara_stress`
   (100,000 and 20,000 packets), then `rmmod` and checks `/dev/dhara` is gone;
3. greps `dmesg` for `WARNING:`, `BUG:`, `Oops`, `Call Trace`, general
   protection faults, hung tasks, refcount and use-after-free reports.

`dhara_stress` phase 1 checks, one by one: `GET_CAPACITY`, `RESET` and
zeroed stats, `-ENOTTY` for an unknown ioctl, `-EAGAIN` on empty and on
full, `-EINVAL` for 39- and 43-byte transfers, that emptiness/fullness is
checked before the user pointer, `poll` masks on empty and full,
`-EFAULT` into an unmapped buffer **without consuming a packet**, a
single bulk read of the whole ring in FIFO order, a bulk write and read
across the wrap point, a blocking read woken by a writer thread 200 ms
later, and that the driver's counters match. Phase 2 runs **4 writer
threads** (batches of 1–4 packets, handling short writes) and **2 reader
threads** (one blocking, one `poll` + `O_NONBLOCK`), each on its own file
descriptor, verifying every payload byte for byte.

### Results (real runs)

Environment: WSL2 on Windows 11 (12 logical CPUs), QEMU 8.2 with KVM,
guest kernel **6.8.0-155-generic** (Ubuntu 24.04), `-smp 4 -m 1024`,
module built with gcc 13.3 and `-Werror` — **zero compiler warnings**.
Full guest log of run 1: [`results/qemu_kernel_test_run1.log`](results/qemu_kernel_test_run1.log).

All phase-1 checks passed in every run (22 per capacity). Phase 2:

| Run | capacity | packets | lost | corrupted | duplicated | short writes | writer sleeps | elapsed | throughput |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 64 | 100,000 | 0 | 0 | 0 | 19,075 | 14,523 | 0.122 s | 819,154 pkt/s |
| 1 | 16 | 20,000 | 0 | 0 | 0 | 3,665 | 3,127 | 0.033 s | 604,440 pkt/s |
| 2 | 64 | 100,000 | 0 | 0 | 0 | — | — | 0.153 s | 652,839 pkt/s |
| 2 | 16 | 20,000 | 0 | 0 | 0 | — | — | 0.044 s | 456,214 pkt/s |
| 3 | 64 | 100,000 | 0 | 0 | 0 | — | — | 0.122 s | 820,439 pkt/s |
| 3 | 16 | 20,000 | 0 | 0 | 0 | — | — | 0.055 s | 364,904 pkt/s |

(— : only the summary lines of runs 2 and 3 were kept.) In every run the
driver's own counters agreed (`written == read == packets`, `count == 0`),
`/dev/dhara` disappeared after `rmmod`, and the dmesg check was clean:

```
dhara: capacity=0 out of range (1..65536)
dhara: loaded: /dev/dhara major=241 minor=0 capacity=64 packets (40 bytes each)
dhara: unloaded: written=100000 read=100000 high_watermark=64
dhara: loaded: /dev/dhara major=241 minor=0 capacity=16 packets (40 bytes each)
dhara: unloaded: written=20000 read=20000 high_watermark=16
QEMU_TEST_DMESG_CLEAN
QEMU_TEST_RESULT=PASS
```

The only taint messages are the expected ones for an unsigned
out-of-tree module (`O`/`E`).

---

# Part 3 — Zephyr RTOS port (`embedded/zephyr/`)

The ring rebuilt from Zephyr kernel primitives and run on the
`qemu_cortex_m3` board (TI LM3S6965, Cortex-M3) under QEMU.

```mermaid
flowchart LR
    subgraph ISR["Interrupt context"]
        TMR["k_timer, 1 ms<br/>rx_timer_isr()<br/>push(K_NO_WAIT)"]
    end
    subgraph TH["Threads"]
        P1["producer 0<br/>prio 6"]
        P2["producer 1<br/>prio 6"]
        C1["consumer 0<br/>prio 5"]
        C2["consumer 1<br/>prio 5"]
    end
    subgraph RING["dhara_ring (lib/dhara_ring.c)"]
        FS["k_sem free_slots<br/>(starts at capacity)"]
        SL["16 slots × 40 B<br/>head/tail under k_spinlock"]
        US["k_sem used_slots<br/>(starts at 0)"]
    end
    ACC["accounting<br/>seen[] · latency<br/>guarded by k_mutex"]
    TMR --> FS
    P1 --> FS
    P2 --> FS
    FS --> SL --> US
    US --> C1 --> ACC
    US --> C2 --> ACC
```

Why these primitives:

- **Counting semaphores** (`free_slots`, `used_slots`) replace the pthread
  condition variables: `push` takes a free slot and gives a used one,
  `pop` does the reverse. `k_sem_take(..., K_NO_WAIT)` and `k_sem_give`
  are ISR-safe, so the same ring works from a timer/RX interrupt.
- **`k_spinlock`** guards the index update. A `k_mutex` can't be taken in
  an ISR; on this single-core target the spinlock masks interrupts for
  one 40-byte copy.
- **`k_mutex`** guards the consumers' shared accounting (thread context
  only).
- From ISR context a blocking timeout is refused with `-EINVAL`;
  `K_NO_WAIT` on a full ring returns `-EBUSY`, and the timer ISR simply
  retries on the next tick (counted as "ISR ring-full retries").

| Path | What it is |
|---|---|
| `embedded/zephyr/lib/dhara_ring.{c,h}` | the Zephyr ring |
| `embedded/zephyr/src/main.c` | sample: 2 producer threads + timer ISR → 2 consumers, plus a micro-benchmark |
| `embedded/zephyr/tests/ring/` | ztest suite (7 tests) |
| `scripts/zephyr_setup.sh` | minimal workspace: Zephyr v4.1.0 (shallow), CMSIS, SDK 0.17.0 with only `arm-zephyr-eabi` |

## Build and run

```
scripts/zephyr_setup.sh ~/zephyrproject
source ~/zephyrproject/.venv/bin/activate
export ZEPHYR_BASE=~/zephyrproject/zephyr
west build -b qemu_cortex_m3 embedded/zephyr -d build/zephyr && west build -d build/zephyr -t run
# or build + run sample and tests with pass/fail checking:
$ZEPHYR_BASE/scripts/twister -T embedded/zephyr -p qemu_cortex_m3 --inline-logs
```

## Results (real run, QEMU, Zephyr v4.1.0)

twister: **2/2 configurations passed, 8/8 test cases passed** (the
sample plus 7 ztests: blocking-pop wakeup, FIFO + payload, full/empty
non-blocking, bad init arguments, push from ISR via `irq_offload`,
timeouts, wraparound). Logs:
[`results/zephyr_qemu_cortex_m3_sample.log`](results/zephyr_qemu_cortex_m3_sample.log),
[`results/zephyr_qemu_cortex_m3_ztest.log`](results/zephyr_qemu_cortex_m3_ztest.log).

```
dhara zephyr port: board qemu_cortex_m3, ring 16 slots of 40 bytes
bench: 10000 x (push+pop) uncontended: 2992347 cycles total, 299 cycles/pair (24916 ns at 12000000 Hz)
run: 2 producer threads x 2000 + timer ISR x 500, 2 consumer threads
packets pushed:   4500 (threads 4000, ISR 500)
packets popped:   4500
unique ids seen:  4500
corrupted:        0
duplicates:       0
lost:             0
ISR ring-full retries: 0
ISR->consumer latency (cycles): min 898 avg 926 max 1014  (ns: min 74833 avg 77166 max 84500)
elapsed: 501 ms uptime, 6008268 cycles
DHARA ZEPHYR PASSED
```

The 501 ms is set by the ISR producer (500 packets at one per 1 ms tick).
The cycle figures are QEMU's *emulated* cycle counter (12 MHz SysTick
clock on this board), not measurements from silicon — see limitations.

---

# CI

`.github/workflows/ci.yml` runs on every push:

| Job | What it does |
|---|---|
| User-space ring buffer | original `stress_test` ×3 with `-Werror`, a ThreadSanitizer build, and builds the `/dev/dhara` tools |
| Kernel module | builds `dhara.ko` against the runner's own kernel headers, then runs `scripts/qemu_test.sh` (full load / stress / unload / dmesg check in QEMU) |
| Zephyr | sets up Zephyr v4.1.0 + SDK 0.17.0 and runs the sample and ztest suite on `qemu_cortex_m3` with twister |

First CI run ([run 50025623140](https://github.com/HxrshRaj/dhara-/actions/runs/50025623140)):
all three jobs passed.

- The module also compiled cleanly against the runner's own kernel,
  **7.0.0-1018-aws** (`vermagic: 7.0.0-1018-aws SMP preempt mod_unload modversions`),
  as well as against 6.8.0-155-generic for the QEMU test.
- QEMU test on the runner (KVM): capacity 64 → 100,000 packets, 0 lost /
  0 corrupted / 0 duplicated, 0.265 s (377,057 pkt/s); capacity 16 →
  20,000 packets, 0 / 0 / 0, 0.055 s (361,614 pkt/s); dmesg clean.
- ThreadSanitizer build of the original stress test: passed, no reports.
- Zephyr: 8/8 test cases passed; the benchmark printed the same
  `299 cycles/pair` as the local run (QEMU's instruction-counting clock is
  deterministic, which is another reason not to read it as hardware time).

# Known limitations

- **Where the numbers come from.** The kernel results were measured
  inside a QEMU/KVM guest on WSL2, and the Zephyr results inside QEMU's
  Cortex-M3 emulation. Neither is bare-metal hardware; the throughput,
  cycle and latency figures describe those environments only. The Zephyr
  port has not been run on a physical board.
- **No lockdep / KASAN.** The guest is a stock Ubuntu generic kernel,
  which is built without `CONFIG_PROVE_LOCKING` or KASAN, so locking
  correctness is shown by the functional and stress tests and a clean
  dmesg, not by lockdep. A debug kernel run would be a stronger check.
- **virtme-ng was not used**; the test boots QEMU directly with a busybox
  initramfs instead.
- **Single device.** The driver registers one minor (`/dev/dhara`); there
  is no per-open ring and no `mmap` interface.
- **Signals:** an interrupted sleep returns `-ERESTARTSYS`; signal
  delivery during a blocked read/write is not exercised by the tests.
- **ISR full-ring path.** In the recorded Zephyr run the consumers
  (higher priority) kept up, so the ISR never found the ring full
  (`ISR ring-full retries: 0`). The `K_NO_WAIT` → `-EBUSY` path is covered
  by the ztest suite from thread context, not from the ISR.
- busybox `insmod` tries two load syscalls, so the `capacity=0`
  rejection appears twice in dmesg.

# shm-ipc

A C++20 cross-process shared-memory IPC bus built on POSIX `shm_open` and double-mapped `mmap` ring buffers. One producer writes variable-length frames straight into shared RAM with zero copies, and up to 8 independent consumer processes read the same stream concurrently while a read-only monitor inspects live lag and throughput.

![Read-only monitor_tui tracking 5 live consumer processes and automatic SIGKILL eviction](docs/monitor_tui.gif)

## How It Works

Each bus is backed by one physical POSIX shared-memory object sized to `1 OS page + N bytes` (where `N` is a power of 2 and a multiple of `page_size()`), mapped into a `1 OS page + 2 * N` virtual address range:

- **Control page (`ControlBlock`)**: placed at offset `0` via placement `new`, split into 10 cache-line-aligned blocks (`64` bytes on x86-64, `128` bytes on Apple Silicon) to avoid false sharing: Line 0 holds setup metadata and `consumer_epoch`, Line 1 holds producer counters (`write_offset`), and Lines 2..9 hold one isolated `ConsumerSlot` per consumer.
- **Double-mapped ring (`[0..N)` and `[N..2N)`)**: both virtual halves point to the exact same physical `N` bytes. A frame that starts near byte `N` and wraps past the end stays one contiguous `std::span<std::byte>` with no split copies or wraparound branches on the hot path.
- **Zero-copy 1-to-N protocol (`BusProducer`, `BusConsumer`)**: producer reserves a slice (`try_reserve`), caller writes payload directly into shared RAM, and `commit()` publishes `write_offset` with `memory_order_release`. Consumers `acquire`-load `write_offset`, read directly through `ReadView`, and advance `read_offset` with `memory_order_release` (or batch with `consume_deferred()` and `flush()`).
- **Backpressure and crash recovery**: producer caches the slowest consumer offset locally in L1 and only scans slots when the ring looks full or `consumer_epoch` changes. Consumer slots use a 3-state CAS (`Free -> Claiming -> Active`) so attaching consumers cannot be falsely evicted before writing their PID and heartbeat; dead (`kill(pid, 0)`) or lease-expired consumers are evicted via CAS so a killed subscriber never blocks the bus.
- **Hardware read-only telemetry (`BusObserver`, `monitor_tui`)**: attaches with `O_RDONLY` and `PROT_READ` so the CPU MMU blocks any accidental writes. `snapshot()` reads every consumer's `read_offset` before `write_offset` to avoid unsigned underflow.

## Repository Layout

- `include/shm_ipc/types.hpp`: semantic integer aliases (`ByteOffset`, `ByteCount`, `TimestampNs`, `FrameSeq`, `ProcessId`) and scoped state enums (`BusState`, `SlotState`).
- `include/shm_ipc/platform.hpp`, `src/platform_linux.cpp`, `src/platform_macos.cpp`: OS page size, `CLOCK_MONOTONIC_RAW` nanoseconds, `cpu_pause()`, Linux core pinning (`pthread_setaffinity_np`), and PID liveness checks.
- `include/shm_ipc/shm_region.hpp`, `src/shm_region.cpp`: move-only RAII `ShmRegion` performing the 4-call double-mapped `mmap` setup and cleanup.
- `include/shm_ipc/ring_layout.hpp`: `FrameHeader`, 8-byte alignment helpers, `ConsumerSlot`, `ControlBlock`, and compile-time `static_assert` layout/lock-free checks.
- `include/shm_ipc/bus_channel.hpp`: `BusProducer`, `BusConsumer`, and `BusObserver`.
- `tests/test_shm_region.cpp`, `tests/test_bus_channel.cpp`: wraparound, `PROT_READ` gating, 25,000-frame TSan stress test, 1-to-3 `fork()` multicast, and live `SIGKILL` eviction tests.
- `tools/monitor_tui.cpp`, `tools/demo_bus.cpp`: zero-dependency ANSI terminal monitor attaching via `OpenMode::AttachReadOnly`, plus a 5-consumer multi-process live traffic and `SIGKILL` eviction demo.
- `bench/hdr_histogram.hpp`, `bench/bench_ipc.cpp`, `bench/plot_latency.py`: L1-resident logarithmic histogram (`<1.6%` error), open-loop 64B benchmark comparing `shm-ipc` against `AF_UNIX` `SOCK_STREAM` sockets (with `--csv` export), and HdrHistogram percentile plotting script.

## Roadmap

- [x] Milestone 1: RAII POSIX `ShmRegion` with double-mapped `mmap`, `O_RDONLY`/`PROT_READ` mode, and cross-process `fork()` wraparound tests
- [x] Milestone 2: Cache-line-aligned `ControlBlock`, zero-copy `BusProducer`/`BusConsumer`, and TSan + multi-process tests
- [x] Milestone 3: 1-to-N multicast fan-out, `SIGKILL`/heartbeat eviction, `BusObserver`, and `PROT_READ` terminal monitor (`monitor_tui`)
- [x] Milestone 4: Open-loop 64B benchmark (`bench_ipc`) comparing `shm-ipc` against `AF_UNIX` sockets with `HdrHistogram`
- [ ] Milestone 5: Bare-metal Linux x86-64 pinned-core latency, 4-way ablation, `perf stat`, and `strace -c` measurements

## Build and Test

ASan and UBSan:

```bash
cmake -S . -B build -G Ninja -DSHM_IPC_ENABLE_ASAN=ON
cmake --build build
ctest --test-dir build --output-on-failure -V
```

ThreadSanitizer:

```bash
cmake -S . -B build-tsan -G Ninja -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=ON
cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure -V
```

Release (`-O3`):

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=OFF
cmake --build build-rel
ctest --test-dir build-rel --output-on-failure -V
```

Linux Clang 18 ASan/UBSan and TSan via Docker:

```bash
docker build -t shm-ipc-linux -f docker/Dockerfile .
docker run --rm --ipc=host --cap-add=SYS_PTRACE shm-ipc-linux
```

## Running the Benchmark and Live Monitor

Run the open-loop 64B comparison (`messages`, `target_rate_msg_per_sec`, `prod_core`, `cons_core`, optional `shm_name`):

```bash
./build-rel/bench_ipc 100000 100000 0 1
./build-rel/bench_ipc 1000000 0 0 1
```

Export percentiles to CSV and generate a log-tail latency curve PNG:

```bash
./build-rel/bench_ipc 1000000 500000 2 3 --csv results.csv
python3 bench/plot_latency.py results.csv docs/latency_percentiles.png --subtitle "Linux x86-64 (pinned cores 2 and 3)"
```

To watch the read-only monitor against live multi-consumer traffic (5 consumer processes plus automatic `SIGKILL` eviction at 10 seconds), start `demo_bus` in Terminal 1:

```bash
./build-rel/demo_bus /shm_demo 45 200000
```

Then attach `monitor_tui` in Terminal 2 using the ring capacity printed by `demo_bus` (`1048576` on 16 KiB macOS pages, `262144` on 4 KiB Linux pages):

```bash
./build-rel/monitor_tui /shm_demo 1048576 50
```

## Platform Notes

- On macOS (Apple Silicon), XNU does not expose hard CPU core pinning, so `pin_current_thread_to_core` returns `false` and `bench_ipc` reports `pinned=no`. macOS is used for development, sanitizer runs, and functional tests; real latency and `perf stat` measurements (Milestone 5) are reserved for bare-metal Linux x86-64.
- POSIX shared-memory names on macOS are limited to 31 characters (`validate_name` enforces this upfront).

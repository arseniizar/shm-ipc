# shm-ipc

Cross-process zero-copy IPC bus in C++20 built over double-mapped POSIX shared memory (`shm_open` and `mmap`).

## Overview

`shm-ipc` transfers variable-length binary frames between independent OS processes without hot-path heap allocations, locks, or syscalls.

Core mechanics:

- **Double-mapped virtual ring (`mmap` mirror):** Reserves `control_size + 2 * data_capacity` contiguous virtual bytes with `PROT_NONE`, then maps the same physical shared-memory data pages twice back-to-back via `MAP_SHARED | MAP_FIXED`. Variable-length messages crossing the end of the ring remain one contiguous `std::span<std::byte>` with zero split-`memcpy` and zero wraparound branches.
- **Lock-free synchronization:** Separate 64-byte aligned cache lines (`alignas(64)`) for producer and consumer atomic indices, cached local shadow indices to avoid cross-core cache-line bouncing, and `acquire`/`release` memory ordering.
- **1-to-N multicast fan-out (SPMC):** A single publisher writes each frame once while multiple subscriber processes read the same physical pages independently, with `min(read_pos)` backpressure and heartbeat-based dead-consumer eviction.
- **OS-enforced passive monitoring:** Telemetry tools attach via `O_RDONLY` and `PROT_READ` so read-only observers cannot mutate live ring memory.

## Roadmap

- [x] Milestone 1: RAII POSIX `ShmRegion` with double-mapped `mmap`, `O_RDONLY`/`PROT_READ` mode, and cross-process `fork()` wraparound tests
- [ ] Milestone 2: Shared-memory control block (`ring_layout.hpp`) and zero-copy variable-length SPSC channel (`spsc_channel.hpp`)
- [ ] Milestone 3: 1-to-N SPMC multicast fan-out, dead-consumer lease eviction, and `PROT_READ` terminal monitor (`monitor_tui`)
- [ ] Milestone 4: Open-loop coordinated-omission-free benchmark (`bench_ipc`) comparing `shm-ipc` against `AF_UNIX` sockets with HdrHistogram
- [ ] Milestone 5: Bare-metal Linux x86-64 pinned-core latency and `perf stat` measurements

## Layout

- `include/shm_ipc/platform.hpp`: System page size, monotonic clock, and Linux thread affinity helper.
- `include/shm_ipc/shm_region.hpp`: RAII POSIX `shm_open`, `ftruncate`, and double-mapped `mmap` wrapper.
- `include/shm_ipc/ring_layout.hpp`: Cross-process control header and 8-byte aligned frame metadata (Milestone 2).
- `include/shm_ipc/spsc_channel.hpp`: Zero-copy `reserve`/`commit` and `peek`/`consume` ring API (Milestone 2).
- `tests/`: Unit, sanitizer, and multi-process `fork()` test suites.
- `tools/`: `PROT_READ` live bus telemetry monitor (Milestone 3).
- `bench/`: Open-loop latency and throughput harness against `AF_UNIX` baseline (Milestone 4).
- `docker/`: Ubuntu 24.04 toolchain container for Linux build and test verification.

## Build and Test

AddressSanitizer and UndefinedBehaviorSanitizer build:

```bash
cmake -S . -B build -G Ninja -DSHM_IPC_ENABLE_ASAN=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

ThreadSanitizer build:

```bash
cmake -S . -B build-tsan -G Ninja -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=ON
cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure
```

Optimized Release build (for benchmarks):

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=OFF
cmake --build build-rel
```

Verify Linux build and tests via Docker:

```bash
docker build -t shm-ipc-linux -f docker/Dockerfile .
docker run --rm --ipc=host shm-ipc-linux
```

## Benchmarks

Pending bare-metal Linux x86-64 measurement on pinned cores (development builds on macOS are used for correctness and sanitizer verification only).

| Transport | Payload | p50 | p99 | p99.9 | Throughput |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `AF_UNIX` socket | 64 B | TBD | TBD | TBD | TBD |
| `shm-ipc` (pinned cores) | 64 B | TBD | TBD | TBD | TBD |

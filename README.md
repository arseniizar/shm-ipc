# shm-ipc

[![Linux CI](https://github.com/arseniizar/shm-ipc/actions/workflows/ci.yml/badge.svg)](https://github.com/arseniizar/shm-ipc/actions/workflows/ci.yml)

Zero-copy C++20 shared-memory IPC bus built on double-mapped POSIX `mmap` ring buffers. One producer writes variable-length frames directly into shared RAM, up to 8 consumer processes read the same stream concurrently, and a `PROT_READ` sidecar monitors throughput and lag without touching the hot path.

![monitor_tui tracking 5 consumer processes and live SIGKILL eviction](docs/monitor_tui.gif)

## How It Works

Each segment allocates `1 OS page + N bytes` of physical RAM (where `N` is a power of 2 and a multiple of `page_size()`), and maps it into `1 OS page + 2 * N` bytes of virtual address space:

```text
Virtual addresses (per process)                 Physical RAM (/dev/shm)
-------------------------------                 -----------------------
[base + 0      .. base + page)        ------->  ControlBlock (10 cache lines)
[base + page   .. base + page + N)    ------->  Data ring (N bytes)
[base + page+N .. base + page + 2*N)  ------->  Same N physical bytes (mirror)
```

Because the second `N`-byte virtual range points to the exact same physical pages as the first, any frame that crosses byte `N` stays one contiguous `std::span<std::byte>` with no wrap-around split or extra copy.

- **Control page layout (`ring_layout.hpp`):** Line 0 holds the immutable header and `consumer_epoch`. Line 1 holds producer counters (`write_offset`, `published_frames`, `backpressure_stalls`, `evicted_consumers`). Lines 2..9 hold 8 isolated `ConsumerSlot` entries (`read_offset`, `consumed_frames`, `heartbeat_ns`, `pid`, `state`).
- **Cache-line isolation (`ring_layout.hpp`):** Hot producer and consumer fields are aligned to 64B on x86-64 (128B on Apple Silicon), checked with `static_assert`. Producer and consumers cache remote offsets in L1 and only re-read shared atomics when needed.
- **Lock-free ordering (`bus_channel.hpp`):** Uses `acquire`/`release` on `write_offset`, `read_offset`, and slot states, and `relaxed` on telemetry counters. Always-lock-free atomics are enforced at compile time.
- **Crash recovery (`bus_channel.hpp`, `platform_*.cpp`):** Consumers join through a 3-state CAS (`Free -> Claiming -> Active`). If a consumer dies (`kill(pid, 0)`) or misses its heartbeat lease, the producer evicts the slot via CAS so one dead process cannot stall the bus.
- **Read-only monitoring (`monitor_tui.cpp`):** Attaches with `O_RDONLY` and `PROT_READ` (`OpenMode::AttachReadOnly`). `BusObserver::snapshot()` loads `read_offset` before `write_offset` so lag math never underflows.

## Benchmarks

Primary run on bare-metal x86-64 Linux: AMD Ryzen 7 5700X (8C/16T, 32 MiB L3, Linux 7.3.11-lqx, no virtualization, `clang++ 23.1.7 -O3`), producer pinned to physical core 2 and consumer to core 3 (`performance` governor, 256 KiB ring, 10k warmup discarded).

![Cross-process 64B open-loop latency percentiles on bare-metal Ryzen 7 5700X](docs/latency_percentiles.png)

### Open-Loop 64B Latency and Peak Throughput

Paced open-loop (1M x 64B at 500k msg/s) and unpaced peak throughput (5M messages for `shm-ipc`, 500k for `AF_UNIX`):

| Transport | min | p50 | p90 | p99 | p99.9 | p99.99 | Peak Rate |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| AF_UNIX SOCK_STREAM | 1,080 ns | 2,272 ns | 3,104 ns | 3,520 ns | 344.1 us | 622.6 us | 1.16M msg/s |
| shm-ipc (mmap ring) | 73 ns | 117 ns | 140 ns | 166 ns | 1.06 us | 28.9 us | 41.45M msg/s |
| Speedup | 14.8x | 19.4x | 22.2x | 21.2x | 326x | 21.5x | 35.7x |

Second bare-metal check on Intel Core i7-8700 (6C/12T, 12 MiB L3, Fedora 45, Linux 7.3.9, `clang++ 23.1.6 -O3`, `powersave` governor, pinned cores 2 and 3, 138 vs 220,088 syscalls):

| Transport | min | p50 | p99 | p99.9 | Peak Rate |
| :--- | :--- | :--- | :--- | :--- | :--- |
| AF_UNIX SOCK_STREAM | 1,228 ns | 2,784 ns | 85.0 us | 103.4 us | 1.02M msg/s |
| shm-ipc (mmap ring) | 83 ns | 166 ns | 226 ns | 9.98 us | 49.56M msg/s |
| Speedup | 14.8x | 16.8x | 376x | 10.4x | 48.7x |

### Ablation and Kernel Overhead (Ryzen 7 5700X)

Paced open-loop (500k x 64B at 500k msg/s), unpaced peak (2M messages for `shm-ipc`, 500k for `AF_UNIX`), and `perf stat` (500k at 500k msg/s):

| Variant | Paced p50 | Paced p99 | Peak Rate | `cache-misses:u` | Kernel `sys` Time |
| :--- | :--- | :--- | :--- | :--- | :--- |
| AF_UNIX baseline | 2,240 ns | 3,296 ns | 1.17M msg/s | 34,650 (user only) | 1.188 s |
| shm-ipc (no shadow cache) | 512 ns | 592 ns | 2.16M msg/s | 5,271,675 | 0.094 s |
| shm-ipc (no `alignas(64)`) | 138 ns | 176 ns | 41.52M msg/s | 1,852,255 | 0.0009 s |
| shm-ipc (full) | 117 ns | 166 ns | 41.51M msg/s | 1,913,427 | 0.0008 s |

- Turning off the shadow cache (`-DSHM_IPC_DISABLE_SHADOW_CACHE`) forces `refresh_slowest_consumer()` on every frame, polling shared consumer atomics and calling `kill(pid, 0)` per message. Paced p50 rises 4.4x (117 ns to 512 ns) and peak throughput drops 19.2x.
- Turning off `alignas(64)` (`-DSHM_IPC_DISABLE_CACHE_ALIGN`) puts producer and consumer fields on shared cache lines, adding 18% to paced p50 (117 ns to 138 ns) from false sharing.
- `perf stat` ran unprivileged (`perf_event_paranoid = 2`), so counters track user-space (`:u`) events only. `AF_UNIX` spends most of its time in kernel mode (1.188 s `sys` vs 0.0008 s for `shm-ipc`).

Syscall counts under `strace -c -f` (100k messages + 10k warmup at 100k msg/s):

| Transport | Total Syscalls | `read` / `write` | What Runs |
| :--- | :--- | :--- | :--- |
| AF_UNIX SOCK_STREAM | 220,082 | 110,004 / 110,002 | 2 syscalls per message |
| shm-ipc (mmap ring) | 131 | 4 / 2 (startup/stdout) | 0 hot-path syscalls; setup `mmap`, 2 `sched_setaffinity`, 34 periodic `kill(pid, 0)` checks |

## API Example

Producer:

```cpp
shm_ipc::ShmRegion region("/my_bus", 1024 * 1024, shm_ipc::OpenMode::CreateExclusive, true);
shm_ipc::BusProducer producer(region);

if (auto grant = producer.try_reserve(sizeof(MyEvent), msg_type)) {
    std::memcpy(grant->payload.data(), &event, sizeof(MyEvent));
    producer.commit();
}
```

Consumer (separate process):

```cpp
shm_ipc::ShmRegion region("/my_bus", 1024 * 1024, shm_ipc::OpenMode::AttachReadWrite);
shm_ipc::BusConsumer consumer(region);

if (auto view = consumer.try_peek()) {
    std::memcpy(&event, view->payload.data(), sizeof(MyEvent));
    consumer.consume();
}
```

## Build, Examples, and Benchmarks

Release build and tests:

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=OFF
cmake --build build-rel
ctest --test-dir build-rel --output-on-failure -V
```

Sanitizer builds (ASan + UBSan, and TSan):

```bash
cmake -S . -B build -G Ninja -DSHM_IPC_ENABLE_ASAN=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -S . -B build-tsan -G Ninja -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=ON && cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
```

Examples (2-process SPSC in `examples/minimal_spsc.cpp`, and 3-process feed -> flat L2 order book + audit fan-out in `examples/order_book_feed.cpp`):

```bash
./build-rel/example_minimal_spsc
./build-rel/example_order_book_feed
```

Live 5-consumer demo with `SIGKILL` eviction at 10s (run in two terminals; pass `1048576` on macOS or `262144` on Linux):

```bash
./build-rel/demo_bus /shm_demo 45 200000
./build-rel/monitor_tui /shm_demo 1048576 50
```

Run the full Linux benchmark suite (builds all 3 ablation variants, runs `ctest`, benchmarks, `perf stat`, and `strace -c`):

```bash
./bench/run_milestone5.sh 2 3
```

Single open-loop run and latency chart:

```bash
./build-rel/bench_ipc 1000000 500000 2 3 --csv results.csv
python3 bench/plot_latency.py results.csv docs/latency_percentiles.png
```

Linux Clang 18 container check:

```bash
docker build -t shm-ipc-linux -f docker/Dockerfile .
docker run --rm --ipc=host --cap-add=SYS_PTRACE shm-ipc-linux
```

## Platform Notes

- **macOS (Apple Silicon):** XNU does not support hard CPU pinning (`pin_current_thread_to_core` returns `false`, `bench_ipc` prints `pinned=no`), and `shm_open` names are capped at 31 characters.
- **Linux (x86-64):** Supports `pthread_setaffinity_np`, `CLOCK_MONOTONIC_RAW` over vDSO, `perf stat`, and `strace -c`.

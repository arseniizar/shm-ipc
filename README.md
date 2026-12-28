# shm-ipc

[![Linux CI](https://github.com/arseniizar/shm-ipc/actions/workflows/ci.yml/badge.svg)](https://github.com/arseniizar/shm-ipc/actions/workflows/ci.yml)

Zero-copy C++20 shared-memory IPC bus over double-mapped POSIX `mmap` ring buffers. One producer writes variable-length frames straight into shared RAM, up to 8 independent consumer processes read the same stream concurrently, and a `PROT_READ` sidecar monitors live throughput and lag with zero hot-path overhead.

![monitor_tui tracking 5 consumer processes and live SIGKILL eviction](docs/monitor_tui.gif)

## Memory Layout

Physical backing size is `1 OS page + N bytes` (`N` is a power of 2 and a multiple of `page_size()`), mapped into `1 OS page + 2 * N` bytes of virtual address space:

```text
Virtual addresses (per process)                 Physical RAM (/dev/shm)
-------------------------------                 -----------------------
[base + 0      .. base + page)        ------->  ControlBlock (10 cache lines)
[base + page   .. base + page + N)    ------->  Data ring (N bytes)
[base + page+N .. base + page + 2*N)  ------->  Same N physical bytes (mirror)
```

- **Line 0**: immutable header (`magic`, `version`, `ring_capacity_bytes`, `producer_pid`) and `consumer_epoch`.
- **Line 1**: producer hot counters (`write_offset`, `published_frames`, `backpressure_stalls`, `evicted_consumers`).
- **Lines 2..9**: 8 cache-line-isolated `ConsumerSlot` entries (`read_offset`, `consumed_frames`, `heartbeat_ns`, `pid`, `state`).

## Architecture

| Component | Design | Files |
| :--- | :--- | :--- |
| Double-mapped RAM | 4-call `mmap` (`PROT_NONE` reserve + 3x `MAP_FIXED`); frames crossing byte `N` stay one contiguous `std::span` with no wrap branches. | `shm_region.hpp`, `shm_region.cpp` |
| Cache isolation | `64B` alignment on x86-64 (`128B` on Apple Silicon) verified via `static_assert`; producer and consumers cache remote cursors in L1. | `ring_layout.hpp`, `types.hpp` |
| Lock-free ordering | `acquire`/`release` on `write_offset`, `read_offset`, and slot state transitions (`relaxed` on telemetry counters); lock-free verified at compile time. | `bus_channel.hpp` |
| Crash eviction | 3-state CAS (`Free -> Claiming -> Active`) prevents startup races; dead PIDs (`kill(pid, 0)`) or stale heartbeats are evicted via CAS. | `bus_channel.hpp`, `platform_*.cpp` |
| Read-only telemetry | `OpenMode::AttachReadOnly` (`O_RDONLY` + `PROT_READ`); `BusObserver::snapshot()` loads `read_offset` before `write_offset` to avoid unsigned underflow. | `bus_channel.hpp`, `monitor_tui.cpp` |
| Benchmarking | L1-resident `HdrHistogram` (`<1.6%` error) + open-loop 64B pacing vs `AF_UNIX` `SOCK_STREAM`, CSV export, and 4-way ablation flags. | `hdr_histogram.hpp`, `bench_ipc.cpp`, `plot_latency.py` |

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

## Build and Test

Release (`-O3`):

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=OFF
cmake --build build-rel
ctest --test-dir build-rel --output-on-failure -V
```

Sanitizers (ASan + UBSan, and TSan):

```bash
cmake -S . -B build -G Ninja -DSHM_IPC_ENABLE_ASAN=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -S . -B build-tsan -G Ninja -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=ON && cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
```

Linux Clang 18 container check:

```bash
docker build -t shm-ipc-linux -f docker/Dockerfile .
docker run --rm --ipc=host --cap-add=SYS_PTRACE shm-ipc-linux
```

## Live Multi-Consumer Demo and Examples

Minimal 2-process example (`examples/minimal_spsc.cpp`) and 3-process market-data feed -> flat L2 order book + audit subscriber fan-out (`examples/order_book_feed.cpp`):

```bash
./build-rel/example_minimal_spsc
./build-rel/example_order_book_feed
```

Terminal 1 (5 consumers across slots 0..4, with live `SIGKILL` eviction at 10s):

```bash
./build-rel/demo_bus /shm_demo 45 200000
```

Terminal 2 (`1048576` on 16 KiB macOS pages, `262144` on 4 KiB Linux pages):

```bash
./build-rel/monitor_tui /shm_demo 1048576 50
```

## Benchmarks

Measured on bare-metal x86-64 Linux (`AMD Ryzen 7 5700X`, 8C/16T, 32 MiB shared L3, `Linux 7.3.11-lqx1-1-lqx`, `Virtualization: none`, `clang++ 23.1.7 -O3`), producer pinned to physical core 2 and consumer pinned to physical core 3 (`performance` governor, `pinned=yes`, `256 KiB` ring, `10,000` warmup frames discarded).

![Cross-process 64B open-loop latency percentiles on bare-metal Ryzen 7 5700X](docs/latency_percentiles.png)

### Open-Loop 64B Latency and Peak Throughput

Paced open-loop (`1,000,000` x 64B @ `500,000 msg/s`) and unpaced peak throughput (`5,000,000` msgs `shm-ipc`, `500,000` msgs `AF_UNIX`):

| Transport | min | p50 | p90 | p99 | p99.9 | p99.99 | Peak Rate |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `AF_UNIX SOCK_STREAM` | `1,080 ns` | `2,272 ns` | `3,104 ns` | `3,520 ns` | `344.1 us` | `622.6 us` | `1.16 M msg/s` |
| `shm-ipc` (mmap ring) | `73 ns` | `117 ns` | `140 ns` | `166 ns` | `1.06 us` | `28.9 us` | `41.45 M msg/s` |
| **Speedup** | **14.8x** | **19.4x** | **22.2x** | **21.2x** | **326x** | **21.5x** | **35.7x** |

Independent verification on bare-metal Intel x86-64 (`Intel Core i7-8700`, 6C/12T, 12 MiB L3, Fedora 45, `Linux 7.3.9`, `clang++ 23.1.6 -O3`, `powersave` governor, pinned cores 2 and 3, `138` vs `220,088` syscalls):

| Transport | min | p50 | p99 | p99.9 | Peak Rate |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `AF_UNIX SOCK_STREAM` | `1,228 ns` | `2,784 ns` | `85.0 us` | `103.4 us` | `1.02 M msg/s` |
| `shm-ipc` (mmap ring) | `83 ns` | `166 ns` | `226 ns` | `9.98 us` | `49.56 M msg/s` |
| **Speedup** | **14.8x** | **16.8x** | **376x** | **10.4x** | **48.7x** |

### 4-Way Ablation and Hardware Counters

Paced (`500,000` x 64B @ `500,000 msg/s`), unpaced peak (`2,000,000` msgs `shm-ipc`, `500,000` `AF_UNIX`), and `perf stat` (`500k @ 500k msg/s`):

| Variant | Paced p50 | Paced p99 | Peak Rate | `cache-misses:u` | Kernel `sys` Time |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `AF_UNIX` baseline | `2,240 ns` | `3,296 ns` | `1.17 M msg/s` | `34,650` (user only) | `1.188 s` |
| `shm-ipc` no shadow cache | `512 ns` | `592 ns` | `2.16 M msg/s` | `5,271,675` | `0.094 s` |
| `shm-ipc` no `alignas(64)` | `138 ns` | `176 ns` | `41.52 M msg/s` | `1,852,255` | `0.0009 s` |
| `shm-ipc` full | `117 ns` | `166 ns` | `41.51 M msg/s` | `1,913,427` | `0.0008 s` |

- Disabling the producer's local shadow cache (`-DSHM_IPC_DISABLE_SHADOW_CACHE`) forces `refresh_slowest_consumer()` on every frame (polling shared `ConsumerSlot` atomics and issuing a `kill(pid, 0)` liveness probe per frame), raising paced p50 by **4.4x** (`117 ns -> 512 ns`), dropping peak throughput by **19.2x** (`41.51 M -> 2.16 M msg/s`), and raising `cache-misses:u` by **2.8x**.
- Disabling `alignas(64)` (`-DSHM_IPC_DISABLE_CACHE_ALIGN`) places producer and consumer hot fields on shared cache lines, adding **+18%** to paced median latency (`117 ns -> 138 ns`) from false sharing.
- `perf stat` ran unprivileged (`perf_event_paranoid = 2`), so hardware counters record user-space (`:u`) events only. `AF_UNIX` spends most of its CPU time inside the kernel (`1.188 s sys` vs `0.0008 s sys` for `shm-ipc`, **1,422x** less kernel CPU time).

### Syscall Audit (`strace -c -f`)

Measured across `100,000` messages + `10,000` warmup @ `100,000 msg/s`:

| Transport | Total Syscalls | Hot-Path `read`/`write` | Notes |
| :--- | :--- | :--- | :--- |
| `AF_UNIX SOCK_STREAM` | `220,082` | `110,004` / `110,002` | 2 syscalls per message |
| `shm-ipc` (mmap ring) | `131` | `0` / `0` | Startup `mmap`/`openat`/`ftruncate`, `2` `sched_setaffinity`, `34` periodic `kill(pid, 0)` probes |

### Reproducing Benchmarks

Run the full automated Linux suite (builds all 3 ablation variants, runs `ctest`, paced + peak benchmarks, 4-way ablation, `perf stat`, and `strace -c`):

```bash
./bench/run_milestone5.sh 2 3
```

Or run a single open-loop comparison and regenerate the percentile chart:

```bash
./build-rel/bench_ipc 1000000 500000 2 3 --csv results.csv
python3 bench/plot_latency.py results.csv docs/latency_percentiles.png
```

## Platform Notes

- **macOS (Apple Silicon):** XNU does not expose hard CPU core pinning (`pin_current_thread_to_core` returns `false`, `bench_ipc` prints `pinned=no`), and POSIX `shm_open` names are capped at 31 characters.
- **Linux (x86-64):** Supports `pthread_setaffinity_np` core pinning, `CLOCK_MONOTONIC_RAW` via vDSO, `perf stat`, and `strace -c`.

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

### Automated Bare-Metal Linux Capture (Ubuntu, Debian, Arch, Fedora)

Install dependencies on native x86-64 Linux (not WSL2 or a VM):

Ubuntu / Debian:

```bash
sudo apt-get update && sudo apt-get install -y clang cmake ninja-build git strace linux-tools-common "linux-tools-$(uname -r)"
```

Arch Linux:

```bash
sudo pacman -S --needed clang cmake ninja git strace perf
```

Fedora:

```bash
sudo dnf install -y clang cmake ninja-build git strace perf
```

Clone and run the full capture script (auto-selects 2 separate physical cores on the same socket, builds all 3 Release ablation variants, runs `ctest`, open-loop + peak benchmarks, 4-way ablation, `perf stat`, and `strace -c`, and packs everything into `milestone5_out.tar.gz`):

```bash
git clone https://github.com/arseniizar/shm-ipc.git
cd shm-ipc
sudo ./bench/run_milestone5.sh
```

### Manual Benchmark and Plotting

Run the open-loop 64B comparison (`messages`, `target_rate`, `prod_core`, `cons_core`) and plot the percentile curve:

```bash
./build-rel/bench_ipc 1000000 500000 2 3 --csv results.csv
python3 bench/plot_latency.py results.csv docs/latency_percentiles.png
```

Bare-metal Linux x86-64 latency, ablation, and `perf stat` results will be published here once collected (unpinned macOS development runs are omitted).

## Platform Notes

- **macOS (Apple Silicon):** XNU does not expose hard CPU core pinning (`pin_current_thread_to_core` returns `false`, `bench_ipc` prints `pinned=no`), and POSIX `shm_open` names are capped at 31 characters.
- **Linux (x86-64):** Supports `pthread_setaffinity_np` core pinning, `CLOCK_MONOTONIC_RAW` via vDSO, `perf stat`, and `strace -c`.

# shm-ipc

Work-in-progress C++20 cross-process zero-copy IPC bus built over double-mapped POSIX shared memory (`shm_open` and `mmap`).

## Planned Design

- Double-mapped virtual ring (`mmap` mirror) so variable-length frames crossing the buffer boundary stay contiguous without split copies.
- Separate 64-byte aligned cache lines (`alignas(64)`) for producer and consumer atomic indices, cached local shadow indices, and `acquire`/`release` memory ordering.
- 1-to-N multicast fan-out (SPMC) with `min(read_pos)` backpressure and heartbeat-based dead-consumer eviction.
- Read-only passive monitoring (`O_RDONLY` and `PROT_READ`) that cannot mutate live ring memory.

## Roadmap

- [x] Milestone 1: RAII POSIX `ShmRegion` with double-mapped `mmap`, `O_RDONLY`/`PROT_READ` mode, and cross-process `fork()` wraparound tests
- [ ] Milestone 2: Shared-memory control block and zero-copy variable-length SPSC channel
- [ ] Milestone 3: 1-to-N SPMC multicast fan-out, dead-consumer lease eviction, and `PROT_READ` terminal monitor
- [ ] Milestone 4: Open-loop benchmark comparing `shm-ipc` against `AF_UNIX` sockets with HdrHistogram
- [ ] Milestone 5: Bare-metal Linux x86-64 pinned-core latency and `perf stat` measurements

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

Optimized Release build:

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DSHM_IPC_ENABLE_ASAN=OFF -DSHM_IPC_ENABLE_TSAN=OFF
cmake --build build-rel
```

Linux ASan/UBSan and TSan verification via Docker:

```bash
docker build -t shm-ipc-linux -f docker/Dockerfile .
docker run --rm --ipc=host --cap-add=SYS_PTRACE shm-ipc-linux
```

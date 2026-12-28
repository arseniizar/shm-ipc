#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${REPO_ROOT}/milestone5_out"
BUILD_ROOT="/tmp/shm_ipc_m5_builds_$$"

cleanup() {
    rm -rf "${BUILD_ROOT}"
}
trap cleanup EXIT

if [[ "$(uname -s)" != "Linux" ]]; then
    echo "ERROR: run_milestone5.sh must be run on Linux (detected $(uname -s))." >&2
    exit 1
fi

if command -v clang++ >/dev/null 2>&1; then
    CXX_BIN="$(command -v clang++)"
elif command -v g++ >/dev/null 2>&1; then
    CXX_BIN="$(command -v g++)"
else
    echo "ERROR: need clang++ or g++ (C++20) installed." >&2
    exit 1
fi

if ! command -v cmake >/dev/null 2>&1; then
    echo "ERROR: cmake is required." >&2
    exit 1
fi

if command -v ninja >/dev/null 2>&1; then
    GEN_ARGS=(-G Ninja)
else
    GEN_ARGS=()
fi

pick_cores() {
    if [[ $# -ge 2 ]]; then
        echo "$1 $2"
        return
    fi
    local picked
    picked="$(lscpu -e=CPU,CORE,SOCKET 2>/dev/null | awk '
        NR == 1 { next }
        {
            cpu = $1; core = $2; sock = $3
            if (sock == "" || core == "") next
            if (first_sock == "") first_sock = sock
            if (sock != first_sock) next
            if (!(core in seen_core)) {
                seen_core[core] = 1
                cpus[++n] = cpu
            }
        }
        END {
            if (n >= 3) {
                print cpus[2], cpus[3]
            } else if (n >= 2) {
                print cpus[1], cpus[2]
            } else {
                print "0 1"
            }
        }
    ')"
    echo "${picked:-0 1}"
}

read -r PROD_CORE CONS_CORE < <(pick_cores "${1:-}" "${2:-}")

rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}" "${BUILD_ROOT}"

echo "=== [1/6] Collecting system info (PROD_CORE=${PROD_CORE}, CONS_CORE=${CONS_CORE}) ==="
{
    echo "Date: $(date -u +"%Y-%m-%dT%H:%M:%SZ")"
    echo "Kernel: $(uname -a)"
    echo "Virtualization: $(systemd-detect-virt 2>/dev/null || echo unknown)"
    echo "Compiler: ${CXX_BIN} ($("${CXX_BIN}" --version | head -n 1))"
    echo "Selected cores: producer=${PROD_CORE}, consumer=${CONS_CORE}"
    echo "perf_event_paranoid: $(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null || echo unknown)"
    echo "CPU governor (core ${PROD_CORE}): $(cat "/sys/devices/system/cpu/cpu${PROD_CORE}/cpufreq/scaling_governor" 2>/dev/null || echo unknown)"
    echo "CPU governor (core ${CONS_CORE}): $(cat "/sys/devices/system/cpu/cpu${CONS_CORE}/cpufreq/scaling_governor" 2>/dev/null || echo unknown)"
    echo ""
    echo "--- lscpu ---"
    lscpu 2>/dev/null || true
    echo ""
    echo "--- lscpu -e ---"
    lscpu -e 2>/dev/null || true
} > "${OUT_DIR}/system_info.txt"

build_variant() {
    local name="$1"
    local extra_flags="$2"
    local bdir="${BUILD_ROOT}/${name}"
    cmake -S "${REPO_ROOT}" -B "${bdir}" "${GEN_ARGS[@]}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_COMPILER="${CXX_BIN}" \
        -DCMAKE_CXX_FLAGS="${extra_flags}" \
        -DSHM_IPC_ENABLE_ASAN=OFF \
        -DSHM_IPC_ENABLE_TSAN=OFF >/dev/null
    cmake --build "${bdir}" --target test_shm_region test_bus_channel bench_ipc >/dev/null
}

echo "=== [2/6] Building 3 Release variants (full, no_align, no_shadow) ==="
build_variant "full" ""
build_variant "no_align" "-DSHM_IPC_DISABLE_CACHE_ALIGN"
build_variant "no_shadow" "-DSHM_IPC_DISABLE_SHADOW_CACHE"

echo "=== [3/6] Running unit tests on full Release build ==="
ctest --test-dir "${BUILD_ROOT}/full" --output-on-failure -V | tee "${OUT_DIR}/ctest.txt"

echo "=== [4/6] Running open-loop 64B benchmark + peak throughput + 4-way ablation ==="
"${BUILD_ROOT}/full/bench_ipc" 1000000 500000 "${PROD_CORE}" "${CONS_CORE}" \
    --csv "${OUT_DIR}/results_paced.csv" | tee "${OUT_DIR}/bench_paced.txt"

{
    echo "--- Unpaced peak throughput: shm-ipc (5,000,000 msgs) ---"
    "${BUILD_ROOT}/full/bench_ipc" 5000000 0 "${PROD_CORE}" "${CONS_CORE}" --only shm
    echo ""
    echo "--- Unpaced peak throughput: AF_UNIX (500,000 msgs) ---"
    "${BUILD_ROOT}/full/bench_ipc" 500000 0 "${PROD_CORE}" "${CONS_CORE}" --only unix
} | tee "${OUT_DIR}/bench_peak.txt"

{
    echo "=== 4-Way Ablation: Paced Open-Loop (500,000 msgs @ 500,000 msg/s) ==="
    echo "[1] AF_UNIX baseline:"
    "${BUILD_ROOT}/full/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only unix
    echo "[2] shm-ipc without alignas(64):"
    "${BUILD_ROOT}/no_align/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only shm
    echo "[3] shm-ipc without local shadow cache:"
    "${BUILD_ROOT}/no_shadow/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only shm
    echo "[4] shm-ipc full (alignas(64) + shadow cache + pinned):"
    "${BUILD_ROOT}/full/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only shm

    echo ""
    echo "=== 4-Way Ablation: Unpaced Peak Throughput (2,000,000 msgs for shm-ipc, 500,000 for AF_UNIX) ==="
    echo "[1] AF_UNIX baseline:"
    "${BUILD_ROOT}/full/bench_ipc" 500000 0 "${PROD_CORE}" "${CONS_CORE}" --only unix
    echo "[2] shm-ipc without alignas(64):"
    "${BUILD_ROOT}/no_align/bench_ipc" 2000000 0 "${PROD_CORE}" "${CONS_CORE}" --only shm
    echo "[3] shm-ipc without local shadow cache:"
    "${BUILD_ROOT}/no_shadow/bench_ipc" 2000000 0 "${PROD_CORE}" "${CONS_CORE}" --only shm
    echo "[4] shm-ipc full (alignas(64) + shadow cache + pinned):"
    "${BUILD_ROOT}/full/bench_ipc" 2000000 0 "${PROD_CORE}" "${CONS_CORE}" --only shm
} | tee "${OUT_DIR}/ablation.txt"

echo "=== [5/6] Running perf stat hardware counters (if permitted) ==="
PERF_EVENTS="cycles,instructions,cache-references,cache-misses,LLC-load-misses,dTLB-load-misses,context-switches"
if command -v perf >/dev/null 2>&1; then
    {
        echo "=== perf stat: AF_UNIX (500,000 msgs @ 500,000 msg/s) ==="
        perf stat -e "${PERF_EVENTS}" "${BUILD_ROOT}/full/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only unix 2>&1 || true
        echo ""
        echo "=== perf stat: shm-ipc no alignas(64) (500,000 msgs @ 500,000 msg/s) ==="
        perf stat -e "${PERF_EVENTS}" "${BUILD_ROOT}/no_align/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only shm 2>&1 || true
        echo ""
        echo "=== perf stat: shm-ipc no shadow cache (500,000 msgs @ 500,000 msg/s) ==="
        perf stat -e "${PERF_EVENTS}" "${BUILD_ROOT}/no_shadow/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only shm 2>&1 || true
        echo ""
        echo "=== perf stat: shm-ipc full (500,000 msgs @ 500,000 msg/s) ==="
        perf stat -e "${PERF_EVENTS}" "${BUILD_ROOT}/full/bench_ipc" 500000 500000 "${PROD_CORE}" "${CONS_CORE}" --only shm 2>&1 || true
    } > "${OUT_DIR}/perf_stat.txt"
    echo "Saved perf_stat.txt"
else
    echo "perf not installed; skipped perf_stat.txt" | tee "${OUT_DIR}/perf_stat.txt"
fi

echo "=== [6/6] Running strace -c syscall comparison (if installed) ==="
if command -v strace >/dev/null 2>&1; then
    {
        echo "=== strace -c -f: AF_UNIX (100,000 msgs @ 100,000 msg/s) ==="
        strace -c -f "${BUILD_ROOT}/full/bench_ipc" 100000 100000 "${PROD_CORE}" "${CONS_CORE}" --only unix 2>&1 || true
        echo ""
        echo "=== strace -c -f: shm-ipc (100,000 msgs @ 100,000 msg/s) ==="
        strace -c -f "${BUILD_ROOT}/full/bench_ipc" 100000 100000 "${PROD_CORE}" "${CONS_CORE}" --only shm 2>&1 || true
    } > "${OUT_DIR}/strace_summary.txt"
    echo "Saved strace_summary.txt"
else
    echo "strace not installed; skipped strace_summary.txt" | tee "${OUT_DIR}/strace_summary.txt"
fi

TAR_PATH="${REPO_ROOT}/milestone5_out.tar.gz"
tar -czf "${TAR_PATH}" -C "${REPO_ROOT}" milestone5_out
echo ""
echo "ALL DONE! Send this file back: ${TAR_PATH}"
ls -lh "${TAR_PATH}"

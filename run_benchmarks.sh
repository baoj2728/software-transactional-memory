#!/usr/bin/env bash
set -euo pipefail

cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release

BIN="./build-release/benchmarks"
OUT="results_final.csv"
MODES=("tl2" "ostm" "eager_opt" "eager_pess" "coarse" "fine")
TRIALS=5

echo "sweep,workload,mode,threads,objects,tx_size,read_pct,trial,elapsed_ms,kops_s,abort_pct" > "$OUT"

run_case() {
    local sweep=$1 workload=$2 threads=$3 objects=$4 tx_size=$5 read_pct=$6
    local ops=200000
    if (( tx_size >= 8 )); then
        ops=50000
    fi
    for trial in $(seq 1 "$TRIALS"); do
        for mode in "${MODES[@]}"; do
            "$BIN" --sweep "$sweep" --workload "$workload" --mode "$mode" \
                   --threads "$threads" --objects "$objects" \
                   --tx-size "$tx_size" --read-pct "$read_pct" \
                   --ops "$ops" --trial "$trial" | tee -a "$OUT"
        done
    done
}

# 1. Contention sweep (bank & counter)
for wl in bank counter; do
    for obj in 4 16 64 256 1024; do
        run_case contention "$wl" 8 "$obj" 2 20
    done
done

# 2. Read-ratio sweep
for r in 0 20 50 80 95; do
    run_case read_ratio bank 8 64 2 "$r"
done

# 3. Transaction size sweep
for tx in 2 4 8 16; do
    run_case tx_size bank 8 64 "$tx" 20
done

# 4. Thread scaling (low contention: 256 objects)
for t in 1 2 4 8; do
    run_case scale_obj256 bank "$t" 256 2 20
done

# 5. Thread scaling (high contention: 8 objects)
for t in 1 2 4 8; do
    run_case scale_obj8 bank "$t" 8 2 20
done

echo "Saved to $OUT"
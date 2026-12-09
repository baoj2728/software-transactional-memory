#!/usr/bin/env bash
set -euo pipefail

# Rebuild first in case benchmarks.cpp was just updated
cmake --build build-release

BIN="./build-release/benchmarks"
OUT="results.csv"

echo "sweep,workload,mode,threads,objects,tx_size,read_pct,elapsed_ms,kops_s,abort_pct" > "$OUT"

run_case() {
    local sweep="$1" workload="$2" mode="$3" threads="$4" objects="$5" tx_size="$6" read_pct="$7"
    local line
    line=$("$BIN" --workload "$workload" --mode "$mode" --threads "$threads" \
                  --objects "$objects" --tx-size "$tx_size" --read-pct "$read_pct" --csv)
    echo "${sweep},${line}" >> "$OUT"
    printf "%-14s | %-7s | %-6s | t=%-2s obj=%-4s tx=%-2s r=%-3s%% | %8s ms | %10s kops/s | abort=%5s%%\n" \
        "$sweep" "$workload" "$mode" "$threads" "$objects" "$tx_size" "$read_pct" \
        "$(echo "$line" | cut -d, -f7)" \
        "$(echo "$line" | cut -d, -f8)" \
        "$(echo "$line" | cut -d, -f9)"
}

echo "=== Sweep 1: Contention (varying --objects at 8 threads, tx=2, read=20%) ==="
for wl in bank counter; do
    for obj in 4 16 64 256 1024; do
        for m in stm coarse fine; do
            run_case "contention" "$wl" "$m" 8 "$obj" 2 20
        done
    done
done

echo ""
echo "=== Sweep 2: Read/Write Ratio (varying --read-pct at 8 threads, obj=64, tx=2) ==="
for r in 0 20 50 80 95; do
    for m in stm coarse fine; do
        run_case "read_ratio" "bank" "$m" 8 64 2 "$r"
    done
done

echo ""
echo "=== Sweep 3: Transaction Size (varying --tx-size at 8 threads, obj=64, read=20%) ==="
for tx in 2 4 8 16; do
    for m in stm coarse fine; do
        run_case "tx_size" "bank" "$m" 8 64 "$tx" 20
    done
done

echo ""
echo "=== Sweep 4: Thread Scaling (1, 2, 4, 8 threads at low vs high contention) ==="
for obj in 256 8; do
    for t in 1 2 4 8; do
        for m in stm coarse fine; do
            run_case "scale_obj${obj}" "bank" "$m" "$t" "$obj" 2 20
        done
    done
done

echo ""
echo "Saved all results to $OUT"

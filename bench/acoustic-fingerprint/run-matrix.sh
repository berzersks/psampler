#!/usr/bin/env bash
set -euo pipefail

bench_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
bench_php="${PSAMPLER_BENCH_PHP:-php}"
bench_seconds="${PSAMPLER_BENCH_SECONDS:-15}"

for sessions in 1 10 100 300 500; do
    "$bench_php" "$bench_dir/run.php" --sessions="$sessions" --seconds="$bench_seconds" --mode=stream
    for signatures in 10 100 1000; do
        for composition in diverse common; do
            for mode in fingerprint both; do
                "$bench_php" "$bench_dir/run.php" --sessions="$sessions" --signatures="$signatures" \
                    --seconds="$bench_seconds" --mode="$mode" --composition="$composition"
            done
        done
    done
done

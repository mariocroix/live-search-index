#!/bin/bash
# Runs every benchmark and saves the results in docs/results/.
#
# Before running: plug the laptop in, close other apps. Takes about 20
# minutes. Each configuration runs 5 times (median reported) with a pause
# in between so a fanless laptop does not slow down from heat.
#
#   bench/run_all.sh                      the real run
#   bench/run_all.sh --repeat 1 --seconds 1 --cooldown 0 --documents 5000
#                                         a quick check that everything works
#
# Extra options are passed to every suite (later options win).

set -e
cd "$(dirname "$0")/.."

cmake --preset release > /dev/null
cmake --build --preset release

BENCH=build/release/bench/lsi_bench
mkdir -p docs/results
OUT="docs/results/results-$(date +%Y-%m-%d-%H%M).md"

{
    echo "# Benchmark results ($(date '+%Y-%m-%d %H:%M'))"
    echo
    "$BENCH" --suite machine "$@"
    echo "## Memory after loading the documents"
    echo
    echo "Heap bytes in use (malloc statistics) after loading, minus before;"
    echo "resident memory (RSS) growth shown for comparison only."
    echo
    echo "| version | documents | heap in use | per document | RSS growth |"
    echo "|---|---|---|---|---|"
    # One process per version: freed memory is not always given back to
    # the system, so measuring both in one process would be wrong.
    "$BENCH" --suite memory --impl cow "$@"
    "$BENCH" --suite memory --impl rwlock "$@"
    echo
    "$BENCH" --suite scaling "$@"
    "$BENCH" --suite indexers "$@"
    "$BENCH" --suite merge --seconds 15 "$@"
    "$BENCH" --suite correctness --seconds 10 "$@"
} | tee "$OUT"

echo
echo "Saved to $OUT"

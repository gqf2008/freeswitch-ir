#!/bin/sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
DATA_DIR=${1:-"$ROOT/docs/review/media-dataplane/stage0-data"}
BIN=${BIN:-"$ROOT/tools/media-plane-bench/fs_stage0"}
BUILD=${BUILD:-1}

if [ "$BUILD" = "1" ]; then
    sh "$ROOT/tools/media-plane-bench/build_stage0.sh" "$BIN"
fi
FLOOR=$(dirname "$BIN")/net_floor
mkdir -p "$DATA_DIR"
{
    echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "git: $(git -C "$ROOT" rev-parse HEAD)"
    echo "host: $(uname -a)"
    echo "cpu: $(sysctl -n machdep.cpu.brand_string 2>/dev/null || true)"
    echo "cores: $(sysctl -n hw.ncpu 2>/dev/null || true)"
    echo "loadavg: $(uptime)"
    echo "ulimit -u: $(ulimit -u)"
    echo "ulimit -n: $(ulimit -n)"
} > "$DATA_DIR/env.txt"
: > "$DATA_DIR/floor.jsonl"
for m in recv relay; do
    for p in 45601 45602 45603; do
        "$FLOOR" "$m" 100000 "$p" >> "$DATA_DIR/floor.jsonl"
    done
done
for spec in "normal ticking" "normal notick" "proxy ticking"; do
    set -- $spec
    m=$1; t=$2
    for rep in 1 2 3; do
        "$BIN" --calls 100 --mode "$m" --timer "$t" --seconds 3 --warmup 1 --idle 1 \
            --json "$DATA_DIR/calls100-$m-$t-rep$rep.json" --conf "$ROOT/tools/media-plane-bench/conf"
    done
    "$BIN" --calls 500 --mode "$m" --timer "$t" --seconds 2 --warmup 1 --idle 1 \
        --json "$DATA_DIR/calls500-$m-$t.json" --conf "$ROOT/tools/media-plane-bench/conf"
done

#!/bin/sh
# Linux Stage 0 baseline matrix: net_floor (flood + recvmmsg + epoll) and
# real FreeSWITCH bridge paths (normal ticking/notick, proxy_media ticking).
set -eu
ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
DATA_DIR=${1:-"$ROOT/docs/review/media-dataplane/stage0-data-linux"}
BIN=${BIN:-"$ROOT/tools/media-plane-bench/fs_stage0-zig"}
FLOOR=$(dirname "$BIN")/net_floor
BUILD=${BUILD:-0}

if [ "$BUILD" = "1" ]; then
    FS_DEPS_PREFIX=${FS_DEPS_PREFIX:-} ZIG_DIR=${ZIG_DIR:-} \
        sh "$ROOT/tools/media-plane-bench/build_stage0.sh" "$BIN"
fi
ulimit -n 65535 2>/dev/null || true
mkdir -p "$DATA_DIR/logs"
{
    echo "date: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "git: $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "host: $(uname -a)"
    echo "cpu: $(awk -F: '/model name/ {gsub(/^ +/,"",$2); print $2; exit}' /proc/cpuinfo 2>/dev/null || true)"
    echo "cores: $(nproc 2>/dev/null || true)"
    echo "loadavg_start: $(uptime)"
    echo "ulimit -u: $(bash -c 'ulimit -u' 2>/dev/null || echo n/a)"
    echo "ulimit -n: $(bash -c 'ulimit -n' 2>/dev/null || echo n/a)"
    echo "freeswitch_bin: $BIN"
    echo "libfreeswitch: $(ldd "$BIN" 2>/dev/null | awk '/libfreeswitch/ {print $3}' || true)"
    echo "libfreeswitch_sha256: $(sha256sum "$(ldd "$BIN" 2>/dev/null | awk '/libfreeswitch/ {print $3}')" 2>/dev/null | awk '{print $1}' || true)"
} > "$DATA_DIR/env.txt"

: > "$DATA_DIR/floor.jsonl"
for m in recv relay recvmmsg; do
    for p in 45601 45602 45603; do
        timeout 30 "$FLOOR" "$m" 100000 "$p" >> "$DATA_DIR/floor.jsonl"
    done
done
# epoll lower bound at 100/500/2000/5000-call leg counts (2*N fds), 50 pps/leg
for cfg in "200:34000" "1000:35000" "4000:38000" "10000:43000"; do
    fds=${cfg%%:*}
    port=${cfg##*:}
    for rep in 1 2; do
        p=$((port + rep * 100))
        timeout 30 "$FLOOR" epoll-recv "$fds" "$p" 50 2 >> "$DATA_DIR/floor.jsonl"
        timeout 30 "$FLOOR" epoll-relay "$fds" "$((p + 10000))" 50 2 >> "$DATA_DIR/floor.jsonl"
    done
done

run_one() {
    calls=$1; mode=$2; timer=$3; reps=$4; secs=$5
    rep=1
    while [ "$rep" -le "$reps" ]; do
        if [ "$reps" -eq 1 ]; then
            out="$DATA_DIR/calls$calls-$mode-$timer.json"
        else
            out="$DATA_DIR/calls$calls-$mode-$timer-rep$rep.json"
        fi
        log="$DATA_DIR/logs/calls$calls-$mode-$timer-rep$rep.log"
        rm -rf /tmp/fs_stage0_rt
        echo "[run] calls=$calls mode=$mode timer=$timer rep=$rep secs=$secs -> $out"
        if [ "$calls" -ge 5000 ]; then
            to=180
        elif [ "$calls" -ge 2000 ]; then
            to=150
        elif [ "$calls" -ge 500 ]; then
            to=90
        else
            to=60
        fi
        timeout "$to" "$BIN" --calls "$calls" --mode "$mode" --timer "$timer" \
            --seconds "$secs" --warmup 1 --idle 1 \
            --json "$out" --conf "$ROOT/tools/media-plane-bench/conf" > "$log" 2>&1
        rep=$((rep + 1))
    done
}

for spec in "normal ticking" "normal notick" "proxy ticking"; do
    set -- $spec
    m=$1; t=$2
    run_one 100 "$m" "$t" 3 3
    run_one 500 "$m" "$t" 3 2
    run_one 2000 "$m" "$t" 1 2
    run_one 5000 "$m" "$t" 1 2
done
echo "loadavg_end: $(uptime)" >> "$DATA_DIR/env.txt"

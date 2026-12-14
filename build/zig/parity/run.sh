#!/bin/bash
# Minimal behavioural parity test: same commit, zig build vs autotools build.
# Usage: build/zig/parity/run.sh [--zig-dir zig-out] [--auto-dir OUT] [--keep]
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$ROOT"

ZIG_DIR=${ZIG_DIR:-$ROOT/zig-out}
AUTO_DIR=${AUTO_DIR:-$ROOT/OUT}
KEEP=0
while [ $# -gt 0 ]; do
  case "$1" in
    --zig-dir) ZIG_DIR=$2; shift 2 ;;
    --auto-dir) AUTO_DIR=$2; shift 2 ;;
    --keep) KEEP=1; shift ;;
    *) echo "unknown arg: $1" >&2; exit 1 ;;
  esac
done

OS=$(uname -s)
if [ "$OS" = "Darwin" ]; then
  LIBNAME=libfreeswitch.dylib
  MOD_SUBDIR=lib/freeswitch/mod
else
  LIBNAME=libfreeswitch.so
  MOD_SUBDIR=lib/freeswitch/mod
fi

find_mod_dir() {
  local dir=$1
  for c in "$dir/$MOD_SUBDIR" "$dir/mod"; do
    if [ -d "$c" ]; then echo "$c"; return 0; fi
  done
  return 1
}

ZIG_MOD=$(find_mod_dir "$ZIG_DIR") || { echo "PARITY FAIL: zig module dir missing under $ZIG_DIR" >&2; exit 1; }
AUTO_MOD=$(find_mod_dir "$AUTO_DIR") || { echo "PARITY FAIL: autotools module dir missing under $AUTO_DIR" >&2; exit 1; }
for b in "$ZIG_DIR/bin/freeswitch" "$ZIG_DIR/bin/fs_cli" "$AUTO_DIR/bin/freeswitch" "$AUTO_DIR/bin/fs_cli"; do
  [ -x "$b" ] || { echo "PARITY FAIL: missing executable $b" >&2; exit 1; }
done

WORK=$(mktemp -d "${TMPDIR:-/tmp}/fs-parity.XXXXXX")
PIDS=()
FAIL=0
cleanup() {
  local rc=$?
  for pid in "${PIDS[@]:-}"; do
    kill "$pid" 2>/dev/null || true
  done
  for pid in "${PIDS[@]:-}"; do
    local i=0
    while kill -0 "$pid" 2>/dev/null && [ $i -lt 20 ]; do sleep 0.1; i=$((i+1)); done
    kill -9 "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
  done
  if [ "$KEEP" = "1" ] || [ "${FAIL:-0}" != "0" ] || [ "$rc" -ne 0 ]; then
    echo "logs kept: $WORK"
  elif [ -n "${WORK:-}" ] && [ -d "$WORK" ] && case "$WORK" in "${TMPDIR:-/tmp}"/fs-parity.*) true;; *) false;; esac; then
    rm -rf "$WORK"
  fi
}
trap cleanup EXIT

dedupe_port() {
  python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'
}
ZIG_PORT=$(dedupe_port)
AUTO_PORT=$(dedupe_port)
while [ "$AUTO_PORT" = "$ZIG_PORT" ]; do AUTO_PORT=$(dedupe_port); done
EVENT_PASSWORD=$(od -An -N8 -tx1 /dev/urandom 2>/dev/null | tr -d ' \n' || true)
[ -n "$EVENT_PASSWORD" ] || EVENT_PASSWORD="parity-$$-$(date +%s)"

prepare_conf() {
  local name=$1 port=$2
  cp -R "$ROOT/build/zig/parity/minimal_conf" "$WORK/conf-$name"
  sed -i.bak -e "s/__EVENT_PORT__/$port/" -e "s/__EVENT_PASSWORD__/$EVENT_PASSWORD/" \
    "$WORK/conf-$name/autoload_configs/event_socket.conf.xml"
  rm -f "$WORK/conf-$name/autoload_configs/event_socket.conf.xml.bak"
  mkdir -p "$WORK/$name"/{base,log,db,run}
}

start_fs() {
  local name=$1 bin=$2 mod=$3 conf=$4 port=$5
  local d="$WORK/$name"
  if [ "$OS" != "Darwin" ]; then
    # autotools install's libfreeswitch is not in the default loader path on Linux
    LD_LIBRARY_PATH="$(dirname "$bin")/../lib:${LD_LIBRARY_PATH:-}" \
      "$bin" -nf -nonat -base "$d/base" -conf "$conf" -mod "$mod" \
      -log "$d/log" -db "$d/db" -run "$d/run" > "$d/stdout.log" 2>&1 &
  else
    "$bin" -nf -nonat -base "$d/base" -conf "$conf" -mod "$mod" \
      -log "$d/log" -db "$d/db" -run "$d/run" > "$d/stdout.log" 2>&1 &
  fi
  local pid=$!
  PIDS+=("$pid")
  echo "$pid" > "$d/pid"
  local i=0
  while [ $i -lt 75 ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
      echo "PARITY FAIL: $name freeswitch exited during startup" >&2
      cat "$d/stdout.log" >&2 || true
      FAIL=1
      return 1
    fi
    if "$(dirname "$bin")/fs_cli" -P "$port" -p "$EVENT_PASSWORD" -x "status" >/dev/null 2>&1; then
      return 0
    fi
    sleep 0.2
    i=$((i+1))
  done
  echo "PARITY FAIL: $name freeswitch did not open event socket on $port" >&2
  cat "$d/stdout.log" >&2 || true
  FAIL=1
  return 1
}

cli() {
  local name=$1 cmd=$2
  local bin port
  if [ "$name" = "zig" ]; then bin="$ZIG_DIR/bin/fs_cli"; port=$ZIG_PORT; else bin="$AUTO_DIR/bin/fs_cli"; port=$AUTO_PORT; fi
  "$bin" -P "$port" -p "$EVENT_PASSWORD" -x "$cmd" 2>&1
}

prepare_conf zig "$ZIG_PORT"
prepare_conf auto "$AUTO_PORT"
start_fs zig "$ZIG_DIR/bin/freeswitch" "$ZIG_MOD" "$WORK/conf-zig" "$ZIG_PORT"
start_fs auto "$AUTO_DIR/bin/freeswitch" "$AUTO_MOD" "$WORK/conf-auto" "$AUTO_PORT"

check_eq() {
  local label=$1 a=$2 b=$3
  if [ -z "$a" ] || [ -z "$b" ]; then
    echo "PARITY FAIL: $label (empty output)" >&2
    FAIL=1
    return
  fi
  if [ "$a" != "$b" ]; then
    echo "PARITY FAIL: $label" >&2
    diff -u <(printf '%s\n' "$b") <(printf '%s\n' "$a") >&2 || true
    FAIL=1
  else
    echo "ok: $label"
  fi
}
check_expected() {
  local label=$1 got=$2 want=$3
  if [ "$got" != "$want" ]; then
    echo "PARITY FAIL: $label (got '$got', want '$want')" >&2
    FAIL=1
  else
    echo "ok: $label"
  fi
}

# 1) version string (same commit + revision format)
ZIG_VER=$(cli zig 'version')
AUTO_VER=$(cli auto 'version')
check_eq "version" "$ZIG_VER" "$AUTO_VER"
case "$ZIG_VER" in FreeSWITCH\ Version\ 1.*64bit*) echo "ok: version format";; *) echo "PARITY FAIL: version format: $ZIG_VER" >&2; FAIL=1;; esac

# 2) every default module loaded on both sides
for m in mod_console mod_commands mod_event_socket mod_dptools mod_dialplan_xml \
         mod_loopback mod_hash mod_expr mod_conference mod_fifo mod_local_stream \
         mod_tone_stream mod_sndfile; do
  Z=$(cli zig "module_exists $m"); A=$(cli auto "module_exists $m")
  check_expected "module_exists $m" "$Z/$A" "true/true"
done

# 3) deterministic core/module commands
check_eq "md5 freeswitch" "$(cli zig 'md5 freeswitch')" "$(cli auto 'md5 freeswitch')"
check_expected "md5 freeswitch value" "$(cli zig 'md5 freeswitch')" "ae5a78faf4f123e3594e38570bc8f828"
check_eq "md5 0123456789abcdef" "$(cli zig 'md5 0123456789abcdef')" "$(cli auto 'md5 0123456789abcdef')"
check_eq "eval expr" "$(cli zig 'eval ${expr(1+2*3)}')" "$(cli auto 'eval ${expr(1+2*3)}')"
check_expected "eval expr value" "$(cli zig 'eval ${expr(1+2*3)}')" "7"
check_eq "eval system" "$(cli zig 'eval ${system(/bin/echo parity)}')" "$(cli auto 'eval ${system(/bin/echo parity)}')"
check_expected "eval system value" "$(cli zig 'eval ${system(/bin/echo parity)}')" "parity"

# 4) registered API/module surface, normalized (drop absolute module filenames)
norm_api() { LC_ALL=C sort; }
norm_mods() { awk -F, 'NR>1 {print $1","$2","$3}' | sort; }
Z_API=$(cli zig 'show api' | norm_api); A_API=$(cli auto 'show api' | norm_api)
check_eq "show api" "$Z_API" "$A_API"
echo "$Z_API" | grep -q '^status,' || { echo "PARITY FAIL: show api missing status" >&2; FAIL=1; }
Z_MODS=$(cli zig 'show modules' | norm_mods); A_MODS=$(cli auto 'show modules' | norm_mods)
check_eq "show modules" "$Z_MODS" "$A_MODS"
echo "$Z_MODS" | grep -q 'mod_commands' || { echo "PARITY FAIL: show modules missing mod_commands" >&2; FAIL=1; }

# 5) exported SWITCH_DECLARE symbols
export_syms() {
  local lib=$1
  if [ "$OS" = "Darwin" ]; then
    nm -gU "$lib" 2>/dev/null | awk '$2=="T"||$2=="D"||$2=="B" {print $3}' | grep '^_switch_' | sort -u
  else
    nm -D --defined-only "$lib" 2>/dev/null | awk '$2=="T"||$2=="D"||$2=="B" {print $3}' | grep '^switch_' | sort -u
  fi
}
Z_SYMS=$(export_syms "$ZIG_DIR/lib/$LIBNAME")
A_SYMS=$(export_syms "$AUTO_DIR/lib/$LIBNAME")
check_eq "exported switch_ symbols" "$Z_SYMS" "$A_SYMS"
NSYMS=$(printf '%s\n' "$Z_SYMS" | grep -c . || true)
if [ "${NSYMS:-0}" -lt 1000 ]; then echo "PARITY FAIL: only $NSYMS exported switch_ symbols" >&2; FAIL=1; else echo "ok: exported symbol count ($NSYMS)"; fi

# Stop both instances gracefully.
cli zig "shutdown" >/dev/null 2>&1 || true
cli auto "shutdown" >/dev/null 2>&1 || true
sleep 1
for pid in "${PIDS[@]}"; do
  if kill -0 "$pid" 2>/dev/null; then kill "$pid" 2>/dev/null || true; fi
done

if [ "$FAIL" = "0" ]; then
  echo "PARITY PASS"
  exit 0
else
  echo "PARITY FAIL"
  for name in zig auto; do
    if [ -f "$WORK/$name/stdout.log" ]; then
      echo "--- $name stdout (tail) ---" >&2
      tail -20 "$WORK/$name/stdout.log" >&2 || true
    fi
  done
  exit 1
fi

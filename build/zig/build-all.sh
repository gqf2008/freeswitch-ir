#!/bin/bash
# One-command multi-platform build for the Zig entry.
#
# Default matrix:
#   macos-arm64   (-Dtarget=aarch64-macos)    -> zig-out-macos-arm64/
#   macos-x86_64  (-Dtarget=x86_64-macos)     -> zig-out-macos-x86_64/
#   linux-x86_64  (-Dtarget=x86_64-linux-gnu) -> zig-out-linux-x86_64/
#   linux-aarch64 (-Dtarget=aarch64-linux-gnu)-> zig-out-linux-aarch64/
#
# Each output dir has bin/{freeswitch,fs_cli}, lib/libfreeswitch.{dylib,so},
# lib/freeswitch/mod/*.so and include/freeswitch/*.h.
#
# Cross-compilation boundaries (see docs/zig-build.md section 9):
#   - Cross-OS (macOS <-> Linux) is NOT supported by build.zig; those targets
#     are reported BLOCKED and must be built on the corresponding OS host
#     (Linux machine/container/CI).
#   - Same-OS cross-arch (macOS arm64 <-> x86_64, Linux x86_64 <-> aarch64)
#     works when dependency libraries for the target arch are available
#     (pkg-config + optional -Dfs-deps-prefix).
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"

ZIG=${ZIG:-zig}
SPECS="macos-arm64:aarch64-macos macos-x86_64:x86_64-macos linux-x86_64:x86_64-linux-gnu linux-aarch64:aarch64-linux-gnu"
REQUESTED=""
CLEAN=0
DRY_RUN=0
ALLOW_BLOCKED=0

usage() {
  cat <<'USAGE'
Usage: build/zig/build-all.sh [options]
  --zig PATH             Zig executable (default: $ZIG or zig)
  --targets LIST         Comma-separated target names/triples (default: all 4)
  --clean                Remove zig-out-<os>-<arch>/ before building each target
  --dry-run              Print commands without executing
  --allow-blocked        Exit 0 when remaining targets are only BLOCKED (not FAIL)
  -h, --help             Show this help
Targets: macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64
         (also accepts triples aarch64-macos x86_64-macos x86_64-linux-gnu aarch64-linux-gnu)
USAGE
}

while [ $# -gt 0 ]; do
  case "$1" in
    --zig) ZIG=$2; shift 2 ;;
    --targets) REQUESTED=$2; shift 2 ;;
    --clean) CLEAN=1; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    --allow-blocked) ALLOW_BLOCKED=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "build-all: unknown argument: $1" >&2; usage >&2; exit 1 ;;
  esac
done

host_os() {
  case "$(uname -s)" in
    Darwin) echo macos ;;
    Linux) echo linux ;;
    *) uname -s | tr '[:upper:]' '[:lower:]' ;;
  esac
}
host_arch() {
  case "$(uname -m)" in
    arm64|aarch64) echo aarch64 ;;
    x86_64|amd64) echo x86_64 ;;
    *) uname -m ;;
  esac
}
HOST_OS=$(host_os)
HOST_ARCH=$(host_arch)

spec_for() {
  local want=$1 s name triple
  for s in $SPECS; do
    name=${s%%:*}
    triple=${s#*:}
    if [ "$want" = "$name" ] || [ "$want" = "$triple" ]; then
      echo "$s"
      return 0
    fi
  done
  return 1
}

if [ -n "$REQUESTED" ]; then
  TARGET_LIST=$(printf '%s' "$REQUESTED" | tr ',' ' ')
else
  TARGET_LIST="macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64"
fi

# Validate requested targets before doing any work.
for req in $TARGET_LIST; do
  if ! spec_for "$req" >/dev/null; then
    echo "build-all: unknown target '$req' (supported: macos-arm64 macos-x86_64 linux-x86_64 linux-aarch64)" >&2
    exit 1
  fi
done

if [ "$DRY_RUN" = "0" ] && ! command -v "$ZIG" >/dev/null 2>&1 && [ ! -x "$ZIG" ]; then
  echo "build-all: zig executable not found: $ZIG" >&2
  exit 1
fi

TMP_SUMMARY=$(mktemp "${TMPDIR:-/tmp}/fs-build-all.XXXXXX")
trap 'rm -f "$TMP_SUMMARY"' EXIT
FAILED=0
BLOCKED=0
BUILT=0

record() {
  printf '%-24s %-12s %s\n' "$1" "$2" "$3" >> "$TMP_SUMMARY"
}

deps_prefix_for() {
  local name=$1 upper
  upper=$(printf '%s' "$name" | tr 'a-z-' 'A-Z_')
  eval "printf '%s' \"\${FS_DEPS_PREFIX_${upper}:-${FS_DEPS_PREFIX:-}}\""
}

check_cross_deps() {
  # Returns 0 if cross-arch build can be attempted; prints a reason otherwise.
  local os=$1 arch=$2 name=$3 deps=$4
  if [ "$os" = "macos" ]; then
    local probe=""
    if [ -n "$deps" ]; then
      for c in "$deps/lib/libsrtp2.dylib" "$deps/lib/libsofia-sip-ua.dylib" "$deps/lib/libsndfile.dylib"; do
        [ -f "$c" ] && probe=$c && break
      done
    else
      for c in /opt/homebrew/lib/libsrtp2.dylib /opt/homebrew/opt/sofia-sip/lib/libsofia-sip-ua.dylib /opt/homebrew/opt/libsndfile/lib/libsndfile.dylib; do
        [ -f "$c" ] && probe=$c && break
      done
    fi
    if [ -z "$probe" ]; then
      echo "no $os dependency libraries found for target arch (set FS_DEPS_PREFIX_<TARGET> and PKG_CONFIG_PATH)"
      return 1
    fi
    if command -v lipo >/dev/null 2>&1; then
      local arches
      arches=$(lipo -archs "$probe" 2>/dev/null || true)
      case " $arches " in
        *" $arch "*) return 0 ;;
        *)
          local upper_name
          upper_name=$(printf '%s' "$name" | tr 'a-z-' 'A-Z_')
          echo "dependency $probe has archs [$arches], not $arch; install $arch dependencies (e.g. x86_64 Homebrew under /usr/local) and set PKG_CONFIG_PATH + FS_DEPS_PREFIX_${upper_name}"
          return 1
          ;;
      esac
    fi
    return 0
  fi
  if [ "$os" = "linux" ]; then
    if [ ! -d "/usr/lib/$arch-linux-gnu" ] && [ ! -d "/usr/lib64" ]; then
      echo "no multiarch library directory /usr/lib/$arch-linux-gnu (install target-arch dev packages and configure pkg-config)"
      return 1
    fi
  fi
  return 0
}

run_target() {
  local req=$1 spec name triple os arch out log deps
  spec=$(spec_for "$req")
  name=${spec%%:*}
  triple=${spec#*:}
  os=${name%%-*}
  arch=${name#*-}
  # On native Linux, an explicit "-linux-gnu" triple selects Zig's minimum
  # glibc (older than host-built shared libraries such as sofia-sip, whose
  # pthread symbols require host glibc 2.34+).  Pin the host glibc version.
  if [ "$os" = "linux" ] && [ "$arch" = "$HOST_ARCH" ]; then
    case "$triple" in
      *-linux-gnu)
        local libc_ver
        libc_ver=$(getconf GNU_LIBC_VERSION 2>/dev/null | awk '{print $2}' || true)
        [ -n "$libc_ver" ] && triple="$triple.$libc_ver"
        ;;
    esac
  fi
  out="$ROOT/zig-out-$name"
  log="$out/build.log"
  deps=$(deps_prefix_for "$name")

  if [ "$os" != "$HOST_OS" ]; then
    echo "BLOCKED  $name: cross-OS target requires a $os host (host is $HOST_OS-$HOST_ARCH); build on $os"
    record "$name" "BLOCKED" "requires $os host"
    BLOCKED=$((BLOCKED + 1))
    return 0
  fi

  if [ "$arch" != "$HOST_ARCH" ] && [ "$DRY_RUN" = "0" ]; then
    local reason
    if ! reason=$(check_cross_deps "$os" "$arch" "$name" "$deps"); then
      echo "BLOCKED  $name: $reason"
      record "$name" "BLOCKED" "$reason"
      BLOCKED=$((BLOCKED + 1))
      return 0
    fi
  fi

  if [ "$DRY_RUN" = "1" ]; then
    echo "[dry-run] $ZIG build --prefix $out -Dfs-prefix=$out -Dtarget=$triple -Dcpu=baseline ${deps:+-Dfs-deps-prefix=$deps}"
    record "$name" "DRY-RUN" "zig-out-$name"
    return 0
  fi

  if [ "$CLEAN" = "1" ]; then
    case "$out" in
      "$ROOT"/zig-out-*) rm -rf "$out" ;;
      *) echo "build-all: refusing to clean unexpected path $out" >&2; return 1 ;;
    esac
  fi
  mkdir -p "$out"

  local cmd=("$ZIG" build --prefix "$out" -Dfs-prefix="$out" -Dtarget="$triple" -Dcpu=baseline)
  if [ -n "$deps" ]; then
    cmd+=("-Dfs-deps-prefix=$deps")
  fi
  printf '[build] %s: ' "$name"
  printf '%q ' "${cmd[@]}"
  printf '\n'
  if ! ( "${cmd[@]}" > "$log" 2>&1 ); then
    echo "FAIL     $name: build failed; log: $log"
    tail -20 "$log" >&2 || true
    record "$name" "FAIL" "see $log"
    FAILED=$((FAILED + 1))
    return 0
  fi

  local libname="libfreeswitch.so"
  [ "$os" = "macos" ] && libname="libfreeswitch.dylib"
  local err=""
  [ -x "$out/bin/freeswitch" ] || err="missing bin/freeswitch"
  [ -x "$out/bin/fs_cli" ] || err="${err:+$err; }missing bin/fs_cli"
  [ -f "$out/lib/$libname" ] || err="${err:+$err; }missing lib/$libname"
  [ -f "$out/include/freeswitch/switch.h" ] || err="${err:+$err; }missing include/freeswitch/switch.h"
  [ -f "$out/include/freeswitch/test/switch_test.h" ] || err="${err:+$err; }missing include/freeswitch/test/switch_test.h"
  local modcount
  modcount=$(find "$out/lib/freeswitch/mod" -maxdepth 1 -name '*.so' -type f 2>/dev/null | wc -l | tr -d ' ')
  [ "${modcount:-0}" -ge 13 ] || err="${err:+$err; }expected >=13 modules in lib/freeswitch/mod (got ${modcount:-0})"
  if [ -n "$err" ]; then
    echo "FAIL     $name: $err"
    record "$name" "FAIL" "$err"
    FAILED=$((FAILED + 1))
    return 0
  fi
  echo "OK       $name -> $out (modules=$modcount)"
  record "$name" "OK" "zig-out-$name (modules=$modcount)"
  BUILT=$((BUILT + 1))
}

for req in $TARGET_LIST; do
  run_target "$req"
done

echo
echo "=== build-all summary ==="
cat "$TMP_SUMMARY"
echo "built=$BUILT failed=$FAILED blocked=$BLOCKED"

if [ "$FAILED" -ne 0 ]; then
  exit 1
fi
if [ "$BLOCKED" -ne 0 ] && [ "$ALLOW_BLOCKED" != "1" ]; then
  echo "PARTIAL: some targets were BLOCKED (see reasons above). Run with --targets on the corresponding host, or pass --allow-blocked." >&2
  exit 2
fi
exit 0

#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
CC=${CC:-cc}
OUT=${1:-"$ROOT/tools/media-plane-bench/fs_stage0"}

SYSROOT=""
if [ "$(uname -s)" = "Darwin" ]; then
    SDK=""
    if [ -d /Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk ]; then
        SDK=/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
    else
        SDK=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)
    fi
    if [ -n "$SDK" ]; then
        SYSROOT="-isysroot $SDK"
    fi
fi

# Prefer a Zig build artifact when requested (ZIG_DIR) or present on Linux.
# Stage 0 Linux measurements must link the Zig-built libfreeswitch, not the
# autotools reference build.
ZIG_DIR=${ZIG_DIR:-}
if [ -z "$ZIG_DIR" ] && [ "$(uname -s)" = "Linux" ]; then
    for cand in "$ROOT"/zig-out-linux-*; do
        if [ -f "$cand/lib/libfreeswitch.so" ]; then ZIG_DIR=$cand; break; fi
    done
fi
FS_DEPS_PREFIX=${FS_DEPS_PREFIX:-}
if [ -n "$ZIG_DIR" ]; then
    LIBCFLAGS="-I$ZIG_DIR/include/freeswitch -I$ROOT/src/include -I$ROOT/libs/esl/src/include -I$ROOT/libs/xmlrpc-c -I$ROOT/libs/libteletone/src"
    if [ -n "$FS_DEPS_PREFIX" ]; then LIBCFLAGS="$LIBCFLAGS -I$FS_DEPS_PREFIX/include"; fi
    CFLAGS="-DHAVE_CONFIG_H $LIBCFLAGS -DCJSON_NESTING_LIMIT=64 -ffast-math"
else
    CFLAGS="-DHAVE_CONFIG_H -I$ROOT -I$ROOT/src/include -I$ROOT/libs/esl/src/include -I$ROOT/libs/xmlrpc-c -I$ROOT/libs/libteletone/src -DCJSON_NESTING_LIMIT=64 -ffast-math"
fi
if [ -n "${HOME:-}" ] && [ -d /opt/homebrew/include ]; then
    CFLAGS="$CFLAGS -I/opt/homebrew/include"
fi
if [ "$(uname -s)" = "Darwin" ]; then
    CFLAGS="$CFLAGS -DMACOSX -DHAVE_OPENSSL"
fi
CFLAGS="$CFLAGS $SYSROOT -Wall -std=gnu99 -Wno-unused-function -Wno-unused-variable -Wno-deprecated-declarations -Wno-unused-but-set-variable -pthread"

mkdir -p "$(dirname "$OUT")"
OBJ=$(mktemp "${TMPDIR:-/tmp}/fs_stage0.XXXXXX.o")
trap 'rm -f "$OBJ"' EXIT
$CC $CFLAGS -c "$ROOT/tools/media-plane-bench/fs_stage0.c" -o "$OBJ"

if [ -n "$ZIG_DIR" ]; then
    LINKFLAGS="-L$ZIG_DIR/lib -Wl,-rpath,$ZIG_DIR/lib -Wl,-rpath-link,$ZIG_DIR/lib -lfreeswitch"
    if [ -n "$FS_DEPS_PREFIX" ]; then
        LINKFLAGS="-Wl,--disable-new-dtags -Wl,-rpath,$FS_DEPS_PREFIX/lib -L$FS_DEPS_PREFIX/lib $LINKFLAGS -Wl,-rpath,$FS_DEPS_PREFIX/lib"
    fi
    $CC $CFLAGS -o "$OUT" "$OBJ" $LINKFLAGS -ldl -lpthread -lm
elif [ -f "$ROOT/libtool" ] && [ -f "$ROOT/libfreeswitch.la" ]; then
    /bin/sh "$ROOT/libtool" --tag=CC --mode=link $CC $CFLAGS -o "$OUT" "$OBJ" "$ROOT/libfreeswitch.la"
else
    echo "fs_stage0: built libfreeswitch not found (set ZIG_DIR or run autotools configure/make)" >&2
    exit 1
fi

if [ "${BUILD_FLOOR:-1}" = "1" ]; then
    FLOOR_OUT="$(dirname "$OUT")/net_floor"
    $CC $SYSROOT -O2 -std=gnu99 -Wall -o "$FLOOR_OUT" "$ROOT/tools/media-plane-bench/net_floor.c"
fi

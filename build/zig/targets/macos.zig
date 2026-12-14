//! macOS target table.  Flags/macros mirror the real `make V=1` lines for the
//! reference configure (`--disable-libvpx --disable-libyuv`, OpenSSL + PNG +
//! FreeType enabled; ODBC/Gumbo/FVAD disabled).  See docs/zig-build.md §4.

const config = @import("../config.zig");
const macros = @import("macos_macros.zig");

pub const table: config.TargetTable = .{
    .os_name = "macos",
    .public_defines = &.{
        "-DMACOSX",
        "-DHAVE_OPENSSL",
        "-DCJSON_NESTING_LIMIT=64",
        "-ffast-math",
    },
    .cxx_defines = &.{
        "-DCJSON_NESTING_LIMIT=64",
        "-ffast-math",
    },
    .core_defines = &.{
        "-DSWITCH_HAVE_PNG",
        "-DSWITCH_HAVE_FREETYPE",
    },
    .apr_defines = &.{
        "-DDARWIN",
        "-DSIGPROCMASK_SETS_THREAD_MASK",
    },
    .core_includes = &.{
        "src/include",
        "libs/libteletone/src",
    },
    .system_includes = &.{
        "/opt/homebrew/opt/sqlite/include",
        "/opt/homebrew/include",
    },
    .system_library_dirs = &.{
        "/opt/homebrew/opt/sqlite/lib",
        "/opt/homebrew/lib",
    },
    .pkg_libs = &.{
        "sqlite3",
        "libcurl",
        "libpcre2-8",
        "speex",
        "speexdsp",
        "miniupnpc",
        "libsrtp2",
        "openssl",
        "spandsp",
        "sofia-sip-ua",
        "libpng",
        "freetype2",
    },
    .system_libs = &.{
        "natpmp",
        "edit",
        "m",
        "dl",
        "pthread",
        "resolv",
    },
    .frameworks = &.{"CoreFoundation"},
    .fs_config = &macros.fs_config,
    .apr_config = &macros.apr_config,
    .apr_header_map = &macros.apr_header_map,
    .needs_macos_sdk = true,
};

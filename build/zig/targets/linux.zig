//! Linux target table.
//! 初版由 macOS 配置表按 Linux/glibc 常见特性整理，**尚未在 Linux 机器上实测**；
//! 在 Linux 上 configure 后请用 build/zig/extract.py --target-config linux 重新
//! 生成 linux_macros.zig 并核对本文件的 flag/库清单（详见 docs/zig-build.md）。

const config = @import("../config.zig");
const macros = @import("linux_macros.zig");

pub const table: config.TargetTable = .{
    .os_name = "linux",
    .public_defines = &.{
        "-D_GNU_SOURCE",
        "-DHAVE_OPENSSL",
        "-DCJSON_NESTING_LIMIT=64",
        "-ffast-math",
        // Linux GCC configure enables API visibility by default (macOS clang
        // does not hit the gnu branch in configure.ac).
        "-fvisibility=hidden",
        "-DSWITCH_API_VISIBILITY=1",
        "-DCJSON_API_VISIBILITY=1",
        "-DHAVE_VISIBILITY=1",
    },
    .cxx_defines = &.{
        "-D_GNU_SOURCE",
        "-DCJSON_NESTING_LIMIT=64",
        "-ffast-math",
        "-fvisibility=hidden",
        "-DSWITCH_API_VISIBILITY=1",
        "-DCJSON_API_VISIBILITY=1",
        "-DHAVE_VISIBILITY=1",
    },
    .core_defines = &.{
        "-DSWITCH_HAVE_PNG",
        "-DSWITCH_HAVE_FREETYPE",
    },
    .apr_defines = &.{
        "-DLINUX",
        "-D_REENTRANT",
        "-D_GNU_SOURCE",
    },
    .core_includes = &.{
        "src/include",
        "libs/libteletone/src",
    },
    // Linux system paths are resolved dynamically from target.cpu.arch in
    // build/zig/fs_build.zig (addSystemPaths): /usr/include + multiarch dirs.
    .system_includes = &.{},
    .system_library_dirs = &.{},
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
        "uuid",
        "m",
        "dl",
        "pthread",
        "resolv",
        "rt",
    },
    .frameworks = &.{},
    .fs_config = &macros.fs_config,
    .apr_config = &macros.apr_config,
    .apr_header_map = &macros.apr_header_map,
    .needs_macos_sdk = false,
};

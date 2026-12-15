//! FreeSWITCH Zig build recipe: generated config headers, APR (fspr), core
//! libfreeswitch, freeswitch binary, fs_cli and loadable modules.
//! See docs/zig-build.md.

const std = @import("std");
const config = @import("config.zig");
const sources = @import("sources.zig");
const modules = @import("modules.zig");

pub const default_modules = [_][]const u8{
    "mod_console",
    "mod_commands",
    "mod_event_socket",
    "mod_dptools",
    "mod_dialplan_xml",
    "mod_loopback",
    "mod_hash",
    "mod_expr",
    "mod_conference",
    "mod_fifo",
    "mod_local_stream",
    "mod_tone_stream",
    "mod_sndfile",
};

pub const BuildOptions = struct {
    target: std.Build.ResolvedTarget,
    optimize: std.builtin.OptimizeMode,
    prefix: []const u8,
    table: *const config.TargetTable,
    gen_dir: std.Build.LazyPath,
    /// Generated APR shadow include tree (all APR headers + generated fspr*.h).
    apr_include: std.Build.LazyPath,
    apr_arch_unix: std.Build.LazyPath,
    am_config: std.Build.LazyPath,
    sdk_root: ?[]const u8,
    sdk_include: ?[]const u8,
    have_edit: bool,
    deps_prefix: ?[]const u8,
};

fn pathExists(b: *std.Build, path: []const u8) bool {
    std.Io.Dir.cwd().access(b.graph.io, path, .{}) catch return false;
    return true;
}

fn findRepoRoot(b: *std.Build) []const u8 {
    const res = b.runFallible(&.{"pwd"}, .{ .stderr_behavior = .ignore, .stdout_limit = .limited(4096) });
    return switch (res) {
        .success => |stdout| std.mem.trim(u8, stdout, " \t\r\n"),
        else => ".",
    };
}

fn validatePrefix(p: []const u8) []const u8 {
    for (p) |ch| {
        if (ch == '\n' or ch == '\r' or ch == 0) {
            std.log.err("Zig build: -Dfs-prefix must not contain control characters (newline/CR/NUL)", .{});
            std.process.exit(1);
        }
    }
    if (p.len == 0) {
        std.log.err("Zig build: -Dfs-prefix must not be empty", .{});
        std.process.exit(1);
    }
    return p;
}

pub fn resolvePrefix(b: *std.Build, opt_prefix: ?[]const u8) []const u8 {
    if (opt_prefix) |p| {
        if (std.fs.path.isAbsolute(p)) return validatePrefix(p);
        const abs = std.fmt.allocPrint(b.allocator, "{s}/{s}", .{ findRepoRoot(b), p }) catch @panic("oom");
        return validatePrefix(abs);
    }
    return std.fmt.allocPrint(b.allocator, "{s}/zig-out", .{findRepoRoot(b)}) catch @panic("oom");
}

fn findMacosSdkRoot(b: *std.Build) ?[]const u8 {
    var sdk: ?[]const u8 = null;
    if (b.graph.environ_map.get("SDKROOT")) |root| {
        if (root.len > 0) sdk = root;
    }
    if (sdk == null) {
        const res = b.runFallible(&.{ "xcrun", "--show-sdk-path" }, .{ .stderr_behavior = .ignore, .stdout_limit = .limited(4096) });
        switch (res) {
            .success => |out| {
                const trimmed = std.mem.trim(u8, out, " \t\r\n");
                if (trimmed.len > 0) sdk = trimmed;
            },
            else => {},
        }
    }
    const root = sdk orelse return null;
    const inc = std.fmt.allocPrint(b.allocator, "{s}/usr/include", .{root}) catch return null;
    if (pathExists(b, inc)) return root;
    return null;
}

pub const Generated = struct {
    dir: std.Build.LazyPath,
    apr_include: std.Build.LazyPath,
    apr_arch_unix: std.Build.LazyPath,
    am_config: std.Build.LazyPath,
};

pub fn makeGenerated(b: *std.Build, target: std.Target, table: *const config.TargetTable, prefix: []const u8, have_edit: bool) Generated {
    const gen = b.addWriteFiles();
    _ = gen.add("switch_private.h", config.renderUndefHeader(b, "build/zig/config/switch_private.h.in", table.fs_config, prefix));
    const am_path = gen.add("switch_am_config.h", config.renderAmConfig(b, target, prefix));
    _ = gen.add("switch_version.h", config.renderVersionHeader(b, config.versionInfo(b)));
    _ = gen.add("esl_config_auto.h", config.renderEslConfig(b, have_edit));

    // APR shadow include tree: copy all APR public/arch headers (so quoted
    // includes such as fspr_arch_*.h -> "fspr_private.h" can never resolve to
    // stale autotools outputs in libs/apr/include) and place generated headers
    // at their canonical tree paths.
    _ = gen.add("apr_include/fspr.h", config.renderPlaceholders(b, "libs/apr/include/fspr.h.in", table.apr_header_map));
    _ = gen.add("apr_include/arch/unix/fspr_private.h", config.renderUndefHeader(b, "build/zig/config/fspr_private.h.in", table.apr_config, prefix));
    for (sources.apr_headers) |rel| {
        const src_rel = std.fmt.allocPrint(b.allocator, "libs/apr/include/{s}", .{rel}) catch @panic("oom");
        const dst_rel = std.fmt.allocPrint(b.allocator, "apr_include/{s}", .{rel}) catch @panic("oom");
        _ = gen.add(dst_rel, config.readText(b, src_rel));
    }
    const dir = gen.getDirectory();
    return .{
        .dir = dir,
        .apr_include = dir.path(b, "apr_include"),
        .apr_arch_unix = dir.path(b, "apr_include/arch/unix"),
        .am_config = am_path,
    };
}

pub fn buildOptions(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    optimize: std.builtin.OptimizeMode,
    prefix: []const u8,
    deps_prefix: ?[]const u8,
) BuildOptions {
    const builtin = @import("builtin");
    if (target.result.os.tag != builtin.os.tag) {
        std.log.err("Zig build currently requires a native target OS (host={s}, target={s}); build natively on macOS or Linux (Linux target table is pending verification on a Linux machine).", .{
            @tagName(builtin.os.tag),
            @tagName(target.result.os.tag),
        });
        std.process.exit(1);
    }
    if (target.result.ptrBitWidth() != 64 or target.result.cpu.arch.endian() != .little) {
        std.log.err("Zig build supports only 64-bit little-endian targets (got {s}, ptr={d}, endian={s}); see docs/zig-build.md.", .{
            @tagName(target.result.cpu.arch),
            target.result.ptrBitWidth(),
            @tagName(target.result.cpu.arch.endian()),
        });
        std.process.exit(1);
    }
    switch (target.result.cpu.arch) {
        .aarch64, .x86_64 => {},
        else => {
            std.log.err("Zig build: unsupported architecture {s} (supported: aarch64, x86_64).", .{@tagName(target.result.cpu.arch)});
            std.process.exit(1);
        },
    }
    const table = config.select(target.result);
    var sdk_root: ?[]const u8 = null;
    var sdk_include: ?[]const u8 = null;
    if (table.needs_macos_sdk and target.result.os.tag == .macos) {
        sdk_root = findMacosSdkRoot(b);
        if (sdk_root) |root| {
            sdk_include = std.fmt.allocPrint(b.allocator, "{s}/usr/include", .{root}) catch null;
        }
    }
    const have_edit = if (target.result.os.tag == .macos)
        sdk_include != null
    else
        pathExists(b, "/usr/include/histedit.h") or pathExists(b, "/usr/include/editline/readline.h");
    const gen = makeGenerated(b, target.result, table, prefix, have_edit);
    return .{
        .target = target,
        .optimize = optimize,
        .prefix = prefix,
        .table = table,
        .gen_dir = gen.dir,
        .apr_include = gen.apr_include,
        .apr_arch_unix = gen.apr_arch_unix,
        .am_config = gen.am_config,
        .sdk_root = sdk_root,
        .sdk_include = sdk_include,
        .have_edit = have_edit,
        .deps_prefix = deps_prefix,
    };
}

fn addSystemPaths(b: *std.Build, mod: *std.Build.Module, opts: BuildOptions) void {
    const t = opts.table;
    const target = opts.target.result;

    if (target.os.tag == .linux) {
        // Use the host glibc headers consistently (ordinary -I, not -isystem):
        // Zig's bundled generic-glibc headers and host multiarch headers have
        // different time64 feature macros and cannot be mixed on Linux.  Add
        // the optional dependency prefix first so e.g. spandsp 3.x wins over
        // an older distro multiarch header with the same name.
        if (opts.deps_prefix) |dp| {
            const inc = std.fmt.allocPrint(b.allocator, "{s}/include", .{dp}) catch @panic("oom");
            if (pathExists(b, inc)) mod.addIncludePath(.{ .cwd_relative = inc });
            const lib = std.fmt.allocPrint(b.allocator, "{s}/lib", .{dp}) catch @panic("oom");
            if (pathExists(b, lib)) mod.addLibraryPath(.{ .cwd_relative = lib });
        }
        if (pathExists(b, "/usr/include")) {
            mod.addIncludePath(.{ .cwd_relative = "/usr/include" });
        }
        const arch = @tagName(target.cpu.arch);
        const arch_inc = std.fmt.allocPrint(b.allocator, "/usr/include/{s}-linux-gnu", .{arch}) catch return;
        if (pathExists(b, arch_inc)) {
            mod.addIncludePath(.{ .cwd_relative = arch_inc });
        }
        const arch_lib = std.fmt.allocPrint(b.allocator, "/usr/lib/{s}-linux-gnu", .{arch}) catch return;
        if (pathExists(b, arch_lib)) mod.addLibraryPath(.{ .cwd_relative = arch_lib });
        mod.addLibraryPath(.{ .cwd_relative = "/usr/lib" });
        return;
    }

    if (opts.sdk_include) |inc| {
        mod.addSystemIncludePath(.{ .cwd_relative = inc });
    }
    if (opts.sdk_root) |root| {
        const fw_dir = std.fmt.allocPrint(b.allocator, "{s}/System/Library/Frameworks", .{root}) catch return;
        const fw_dir2 = std.fmt.allocPrint(b.allocator, "{s}/Library/Frameworks", .{root}) catch return;
        if (pathExists(b, fw_dir)) mod.addSystemFrameworkPath(.{ .cwd_relative = fw_dir });
        if (pathExists(b, fw_dir2)) mod.addSystemFrameworkPath(.{ .cwd_relative = fw_dir2 });
    }
    for (t.system_includes) |dir0| {
        const dir = if (opts.deps_prefix) |dp| blk: {
            if (std.mem.startsWith(u8, dir0, "/opt/homebrew")) {
                break :blk std.fmt.allocPrint(b.allocator, "{s}{s}", .{ dp, dir0["/opt/homebrew".len..] }) catch @panic("oom");
            }
            break :blk dir0;
        } else dir0;
        if (pathExists(b, dir)) mod.addIncludePath(.{ .cwd_relative = dir });
    }
    for (t.system_library_dirs) |dir0| {
        const dir = if (opts.deps_prefix) |dp| blk: {
            if (std.mem.startsWith(u8, dir0, "/opt/homebrew")) {
                break :blk std.fmt.allocPrint(b.allocator, "{s}{s}", .{ dp, dir0["/opt/homebrew".len..] }) catch @panic("oom");
            }
            break :blk dir0;
        } else dir0;
        if (pathExists(b, dir)) mod.addLibraryPath(.{ .cwd_relative = dir });
    }
    if (opts.sdk_root) |root| {
        // Explicit -Dtarget=... disables Zig's native SDK search; add SDK
        // usr/lib after dependency dirs so Homebrew libraries (e.g. sqlite)
        // still win over older SDK stubs.
        const lib_dir = std.fmt.allocPrint(b.allocator, "{s}/usr/lib", .{root}) catch return;
        if (pathExists(b, lib_dir)) mod.addLibraryPath(.{ .cwd_relative = lib_dir });
    }
}

fn addCoreIncludes(b: *std.Build, mod: *std.Build.Module, opts: BuildOptions) void {
    mod.addIncludePath(opts.gen_dir);
    mod.addIncludePath(opts.apr_include);
    mod.addIncludePath(opts.apr_arch_unix);
    for (opts.table.core_includes) |dir| {
        mod.addIncludePath(b.path(dir));
    }
    // DEFAULT_INCLUDES from the autotools Makefile (kept for parity).
    if (pathExists(b, "libs/esl/src/include")) mod.addIncludePath(b.path("libs/esl/src/include"));
    if (pathExists(b, "libs/xmlrpc-c")) mod.addIncludePath(b.path("libs/xmlrpc-c"));
    addSystemPaths(b, mod, opts);
}

fn addModuleIncludes(b: *std.Build, mod: *std.Build.Module, opts: BuildOptions) void {
    mod.addIncludePath(opts.gen_dir);
    mod.addIncludePath(b.path("src/include"));
    mod.addIncludePath(b.path("libs/libteletone/src"));
    addSystemPaths(b, mod, opts);
}

fn addSystemLibs(b: *std.Build, mod: *std.Build.Module, opts: BuildOptions, include_libedit: bool) void {
    _ = b;
    const t = opts.table;
    for (t.pkg_libs) |name| {
        mod.linkSystemLibrary(name, .{ .use_pkg_config = .yes });
    }
    for (t.system_libs) |name| {
        if (!include_libedit and std.mem.eql(u8, name, "edit")) continue;
        mod.linkSystemLibrary(name, .{ .use_pkg_config = .no });
    }
    for (t.frameworks) |fw| {
        mod.linkFramework(fw, .{});
    }
}

fn appendLinuxCompatFlags(b: *std.Build, flags: *std.ArrayList([]const u8), opts: BuildOptions) void {
    if (opts.target.result.os.tag == .linux) {
        // Host glibc headers redefine a few predefined target macros (e.g.
        // __GLIBC_MINOR__/__INT64_C); values are identical on the native host.
        flags.append(b.allocator, "-Wno-macro-redefined") catch @panic("oom");
        // Zig emits pkg-config -I flags before module include paths, so an
        // older distro multiarch header (e.g. spandsp 0.x) can shadow the
        // dependency prefix.  Put the prefix include first via -cflags.
        if (opts.deps_prefix) |dp| {
            const inc = std.fmt.allocPrint(b.allocator, "-I{s}/include", .{dp}) catch @panic("oom");
            flags.append(b.allocator, inc) catch @panic("oom");
        }
    }
}

fn coreFlags(b: *std.Build, opts: BuildOptions) []const []const u8 {
    var flags: std.ArrayList([]const u8) = .empty;
    const a = b.allocator;
    flags.append(a, "-DHAVE_CONFIG_H") catch @panic("oom");
    flags.appendSlice(a, opts.table.public_defines) catch @panic("oom");
    flags.appendSlice(a, opts.table.core_defines) catch @panic("oom");
    flags.appendSlice(a, opts.table.apr_defines) catch @panic("oom");
    // Semantic flag from SWITCH_ANSI_CFLAGS (warnings trimmed).
    flags.append(a, "-std=c99") catch @panic("oom");
    // Zig .fast defines NDEBUG; the autotools compile line does not.
    flags.append(a, "-UNDEBUG") catch @panic("oom");
    appendLinuxCompatFlags(b, &flags, opts);
    return flags.items;
}

fn cxxFlags(b: *std.Build, opts: BuildOptions, extra: []const []const u8) []const []const u8 {
    var flags: std.ArrayList([]const u8) = .empty;
    const a = b.allocator;
    flags.append(a, "-DHAVE_CONFIG_H") catch @panic("oom");
    flags.appendSlice(a, opts.table.cxx_defines) catch @panic("oom");
    flags.appendSlice(a, extra) catch @panic("oom");
    flags.append(a, "-UNDEBUG") catch @panic("oom");
    appendLinuxCompatFlags(b, &flags, opts);
    return flags.items;
}

fn moduleFlags(b: *std.Build, opts: BuildOptions, extra: []const []const u8) []const []const u8 {
    var flags: std.ArrayList([]const u8) = .empty;
    const a = b.allocator;
    flags.append(a, "-DHAVE_CONFIG_H") catch @panic("oom");
    flags.appendSlice(a, opts.table.public_defines) catch @panic("oom");
    flags.append(a, "-std=c99") catch @panic("oom");
    flags.appendSlice(a, extra) catch @panic("oom");
    flags.append(a, "-UNDEBUG") catch @panic("oom");
    appendLinuxCompatFlags(b, &flags, opts);
    return flags.items;
}

pub fn addFsprLib(b: *std.Build, opts: BuildOptions) *std.Build.Step.Compile {
    const mod = b.createModule(.{
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
    });
    const flags = blk: {
        var f: std.ArrayList([]const u8) = .empty;
        f.append(b.allocator, "-DHAVE_CONFIG_H") catch @panic("oom");
        f.appendSlice(b.allocator, opts.table.apr_defines) catch @panic("oom");
        f.append(b.allocator, "-UNDEBUG") catch @panic("oom");
        appendLinuxCompatFlags(b, &f, opts);
        break :blk f.items;
    };
    mod.addIncludePath(opts.gen_dir);
    mod.addIncludePath(opts.apr_include);
    mod.addIncludePath(opts.apr_arch_unix);
    addSystemPaths(b, mod, opts);
    mod.addCSourceFiles(.{
        .root = b.path("libs/apr"),
        .files = &sources.apr_sources,
        .flags = flags,
    });
    const lib = b.addLibrary(.{
        .name = "fspr",
        .linkage = .static,
        .root_module = mod,
    });
    return lib;
}

pub fn addCoreLib(b: *std.Build, opts: BuildOptions, fspr: *std.Build.Step.Compile) *std.Build.Step.Compile {
    const mod = b.createModule(.{
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
        .link_libcpp = true,
    });
    addCoreIncludes(b, mod, opts);
    mod.addCSourceFiles(.{
        .root = b.path("."),
        .files = &sources.core_sources,
        .flags = coreFlags(b, opts),
    });
    if (sources.core_cpp_sources.len > 0) {
        // Real CXX compile line uses DEFS + AM_CPPFLAGS (SWITCH_AM_CXXFLAGS) +
        // CPPFLAGS; it does not include SWITCH_ANSI_CFLAGS (-std=c99 is C only)
        // or AM_CFLAGS platform defines.  Keep the C++ translation unit separate.
        mod.addCSourceFiles(.{
            .root = b.path("."),
            .files = &sources.core_cpp_sources,
            .flags = cxxFlags(b, opts, &.{}),
            .language = .cpp,
        });
    }
    mod.linkLibrary(fspr);
    addSystemLibs(b, mod, opts, true);
    // zlib is needed by curl/png on some platforms; harmless if unused.
    mod.linkSystemLibrary("z", .{ .use_pkg_config = .no });

    const lib = b.addLibrary(.{
        .name = "freeswitch",
        .linkage = .dynamic,
        .root_module = mod,
    });
    lib.each_lib_rpath = false;
    return lib;
}

pub fn addBinary(b: *std.Build, opts: BuildOptions, core: *std.Build.Step.Compile) *std.Build.Step.Compile {
    const mod = b.createModule(.{
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
    });
    addCoreIncludes(b, mod, opts);
    mod.addCSourceFiles(.{
        .root = b.path("."),
        .files = &.{"src/switch.c"},
        .flags = coreFlags(b, opts),
    });
    // Link via -L<core output dir> -lfreeswitch instead of linkLibrary: Zig
    // 0.17 otherwise injects a .zig-cache LC_RPATH into the executable even
    // with each_lib_rpath=false, which would let dyld load a second copy.
    mod.addLibraryPath(core.getEmittedBin().dirname());
    mod.linkSystemLibrary("freeswitch", .{ .use_pkg_config = .no });
    addSystemLibs(b, mod, opts, true);
    mod.linkSystemLibrary("z", .{ .use_pkg_config = .no });
    if (opts.target.result.os.tag == .macos) {
        mod.addRPathSpecial("@executable_path/../lib");
    } else {
        mod.addRPathSpecial("$ORIGIN/../lib");
    }
    const exe = b.addExecutable(.{
        .name = "freeswitch",
        .root_module = mod,
    });
    exe.headerpad_max_install_names = true;
    exe.each_lib_rpath = false;
    return exe;
}

pub fn addFsCli(b: *std.Build, opts: BuildOptions) *std.Build.Step.Compile {
    const have_edit = opts.have_edit;
    const mod = b.createModule(.{
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
    });
    mod.addIncludePath(opts.gen_dir);
    mod.addIncludePath(b.path("libs/esl/src/include"));
    mod.addIncludePath(b.path("libs/esl"));
    addSystemPaths(b, mod, opts);
    if (have_edit) {
        mod.linkSystemLibrary("edit", .{ .use_pkg_config = .no });
    }
    mod.linkSystemLibrary("m", .{ .use_pkg_config = .no });
    if (opts.target.result.os.tag == .linux) {
        mod.linkSystemLibrary("pthread", .{ .use_pkg_config = .no });
    }
    var flags_list: std.ArrayList([]const u8) = .empty;
    flags_list.appendSlice(b.allocator, opts.table.public_defines) catch @panic("oom");
    flags_list.appendSlice(b.allocator, &.{ "-D_GNU_SOURCE", "-DCJSON_NESTING_LIMIT=64", "-ffast-math", "-std=c99", "-UNDEBUG" }) catch @panic("oom");
    appendLinuxCompatFlags(b, &flags_list, opts);
    const flags = flags_list.items;
    var cli_files: std.ArrayList([]const u8) = .empty;
    cli_files.append(b.allocator, "libs/esl/fs_cli.c") catch @panic("oom");
    cli_files.appendSlice(b.allocator, &sources.esl_sources) catch @panic("oom");
    mod.addCSourceFiles(.{
        .root = b.path("."),
        .files = cli_files.items,
        .flags = flags,
    });
    const exe = b.addExecutable(.{
        .name = "fs_cli",
        .root_module = mod,
    });
    exe.headerpad_max_install_names = true;
    exe.each_lib_rpath = false;
    return exe;
}

pub fn findModule(name: []const u8) ?modules.Module {
    for (modules.all) |m| {
        if (std.mem.eql(u8, m.name, name)) return m;
    }
    return null;
}

pub fn resolveModuleNames(b: *std.Build, extra_csv: ?[]const u8) []const []const u8 {
    var names: std.ArrayList([]const u8) = .empty;
    for (default_modules) |n| names.append(b.allocator, n) catch @panic("oom");
    if (extra_csv) |csv| {
        var it = std.mem.splitScalar(u8, csv, ',');
        while (it.next()) |tok| {
            const name = std.mem.trim(u8, tok, " \t\r\n");
            if (name.len == 0) continue;
            if (findModule(name) == null) {
                std.log.err("unknown module {s}; run `zig build -Dfs-modules-list=true` to list modules", .{name});
                std.process.exit(1);
            }
            var dup = false;
            for (names.items) |x| {
                if (std.mem.eql(u8, x, name)) dup = true;
            }
            if (!dup) names.append(b.allocator, b.dupe(name)) catch @panic("oom");
        }
    }
    return names.items;
}

pub fn printModuleList(b: *std.Build) void {
    var buf: [65536]u8 = undefined;
    var w = std.Io.File.stderr().writer(b.graph.io, &buf);
    const iface = &w.interface;
    iface.print("\nModules ({d}):\n", .{modules.all.len}) catch {};
    for (modules.all) |m| {
        iface.print("  {s:<28} {s:<14} files={d} libs=", .{ m.name, m.category, m.files.len }) catch {};
        for (m.ext_libs) |l| iface.print("{s} ", .{l}) catch {};
        iface.print("\n", .{}) catch {};
    }
    iface.flush() catch {};
}

pub fn addModule(
    b: *std.Build,
    opts: BuildOptions,
    core: *std.Build.Step.Compile,
    m: modules.Module,
    dest_dir: std.Build.Step.InstallArtifact.Options.Dir,
    depend_to: *std.Build.Step,
) void {
    if (m.files.len == 0) {
        std.log.err("module {s}: empty source list in manifest (external SDK/special module)", .{m.name});
        std.process.exit(1);
    }
    const mod = b.createModule(.{
        .target = opts.target,
        .optimize = opts.optimize,
        .link_libc = true,
    });
    addModuleIncludes(b, mod, opts);
    // Module-specific flags from Makefile.am; convert repo-relative -I paths to
    // explicit include paths so they work independent of cwd.
    var extra_defs: std.ArrayList([]const u8) = .empty;
    for (m.cflags) |f| {
        if (std.mem.startsWith(u8, f, "-I")) {
            const rel = f[2..];
            if (rel.len > 0 and !std.fs.path.isAbsolute(rel) and pathExists(b, rel)) {
                mod.addIncludePath(b.path(rel));
            }
        } else {
            extra_defs.append(b.allocator, f) catch @panic("oom");
        }
    }

    var c_files: std.ArrayList([]const u8) = .empty;
    var cpp_files: std.ArrayList([]const u8) = .empty;
    for (m.files) |f| {
        if (std.mem.endsWith(u8, f, ".cpp") or std.mem.endsWith(u8, f, ".cc")) {
            cpp_files.append(b.allocator, f) catch @panic("oom");
        } else {
            c_files.append(b.allocator, f) catch @panic("oom");
        }
    }
    if (c_files.items.len > 0) {
        mod.addCSourceFiles(.{
            .root = b.path("."),
            .files = c_files.items,
            .flags = moduleFlags(b, opts, extra_defs.items),
        });
    }
    if (cpp_files.items.len > 0) {
        mod.link_libcpp = true;
        var cxx_extra: std.ArrayList([]const u8) = .empty;
        for (extra_defs.items) |f| {
            if (std.mem.startsWith(u8, f, "-std=")) continue;
            cxx_extra.append(b.allocator, f) catch @panic("oom");
        }
        mod.addCSourceFiles(.{
            .root = b.path("."),
            .files = cpp_files.items,
            .flags = cxxFlags(b, opts, cxx_extra.items),
            .language = .cpp,
        });
    }
    mod.addLibraryPath(core.getEmittedBin().dirname());
    mod.linkSystemLibrary("freeswitch", .{ .use_pkg_config = .no });
    for (m.ext_libs) |libname| {
        mod.linkSystemLibrary(libname, .{ .use_pkg_config = .yes });
    }
    addSystemPaths(b, mod, opts);
    if (opts.target.result.os.tag == .macos) {
        mod.addRPathSpecial("@loader_path/../../");
    } else {
        mod.addRPathSpecial("$ORIGIN/../..");
    }
    const lib = b.addLibrary(.{
        .name = m.name,
        .linkage = .dynamic,
        .root_module = mod,
    });
    lib.linker_allow_shlib_undefined = true;
    lib.each_lib_rpath = false;
    const sub_path = std.fmt.allocPrint(b.allocator, "{s}.so", .{m.name}) catch @panic("oom");
    const inst = b.addInstallArtifact(lib, .{ .dest_dir = dest_dir, .dest_sub_path = sub_path });
    depend_to.dependOn(&inst.step);
}

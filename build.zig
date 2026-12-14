const std = @import("std");
const fs = @import("build/zig/fs_build.zig");
const sources = @import("build/zig/sources.zig");

pub fn build(b: *std.Build) void {
    // Use baseline CPU features by default so artifacts do not silently depend
    // on the build host's CPU generation (pass -Dcpu=native to opt in).
    const target = b.standardTargetOptions(.{ .default_target = .{ .cpu_model = .baseline } });
    // Default to ReleaseFast: the C sources contain legacy UB that Zig's Debug
    // C checks would trap on at startup (same reason as the old toolchain).
    const optimize = b.option(
        std.builtin.OptimizeMode,
        "optimize",
        "Optimization mode (default: ReleaseFast)",
    ) orelse .fast;

    const list_only = b.option(bool, "fs-modules-list", "Print the available modules and exit") orelse false;
    if (list_only) {
        fs.printModuleList(b);
        return;
    }

    const prefix_opt = b.option([]const u8, "fs-prefix", "Install prefix baked into generated SWITCH_*_DIR macros (default: <repo>/zig-out)");
    const prefix = fs.resolvePrefix(b, prefix_opt);
    const deps_prefix = b.option([]const u8, "fs-deps-prefix", "Override /opt/homebrew paths for cross-arch dependency prefixes (macOS)");

    const opts = fs.buildOptions(b, target, optimize, prefix, deps_prefix);

    // ---- APR / fspr static library ----
    const fspr = fs.addFsprLib(b, opts);
    const core_step = b.step("core", "Build libfreeswitch (core)");
    const modules_step = b.step("modules", "Build loadable modules");
    const fs_step = b.step("freeswitch", "Build the freeswitch executable");
    const fscli_step = b.step("fs-cli", "Build fs_cli");
    const full_step = b.step("full", "Build core + freeswitch + fs_cli + default modules and install headers/artifacts");

    // ---- core library ----
    const core = fs.addCoreLib(b, opts, fspr);
    const core_name = if (target.result.os.tag == .macos) "libfreeswitch.dylib" else "libfreeswitch.so";
    const core_inst = b.addInstallArtifact(core, .{
        .dest_dir = .{ .override = .{ .custom = "lib" } },
        .dest_sub_path = core_name,
    });
    core_step.dependOn(&core_inst.step);

    // ---- main binary ----
    const fsw = fs.addBinary(b, opts, core);
    const fsw_inst = b.addInstallArtifact(fsw, .{
        .dest_dir = .{ .override = .{ .custom = "bin" } },
    });
    fs_step.dependOn(&fsw_inst.step);
    fs_step.dependOn(&core_inst.step);

    // ---- fs_cli (ESL client, does not link libfreeswitch) ----
    const fscli = fs.addFsCli(b, opts);
    const fscli_inst = b.addInstallArtifact(fscli, .{
        .dest_dir = .{ .override = .{ .custom = "bin" } },
    });
    fscli_step.dependOn(&fscli_inst.step);

    // ---- modules ----
    const mod_dir = std.Build.Step.InstallArtifact.Options.Dir{ .override = .{ .custom = "lib/freeswitch/mod" } };
    const extra_modules = b.option([]const u8, "fs-modules", "Comma-separated additional modules (appended to the default list)");
    const module_names = fs.resolveModuleNames(b, extra_modules);
    for (module_names) |name| {
        const m = fs.findModule(name) orelse {
            std.log.err("unknown module {s}", .{name});
            std.process.exit(1);
        };
        fs.addModule(b, opts, core, m, mod_dir, modules_step);
    }
    modules_step.dependOn(&core_inst.step);

    // Install public headers (library_include_HEADERS) and test headers.
    for (sources.public_headers) |hdr| {
        if (std.mem.eql(u8, hdr, "src/include/switch_am_config.h")) continue;
        const base = std.fs.path.basename(hdr);
        const dest = std.fmt.allocPrint(b.allocator, "include/freeswitch/{s}", .{base}) catch @panic("oom");
        const inst = b.addInstallFileWithDir(b.path(hdr), .prefix, dest);
        b.getInstallStep().dependOn(&inst.step);
        full_step.dependOn(&inst.step);
    }
    for (sources.public_test_headers) |hdr| {
        const base = std.fs.path.basename(hdr);
        const dest = std.fmt.allocPrint(b.allocator, "include/freeswitch/test/{s}", .{base}) catch @panic("oom");
        const inst = b.addInstallFileWithDir(b.path(hdr), .prefix, dest);
        b.getInstallStep().dependOn(&inst.step);
        full_step.dependOn(&inst.step);
    }
    const am_inst = b.addInstallFileWithDir(opts.am_config, .prefix, "include/freeswitch/switch_am_config.h");
    b.getInstallStep().dependOn(&am_inst.step);
    full_step.dependOn(&am_inst.step);

    // Default `zig build` installs everything.
    b.getInstallStep().dependOn(&core_inst.step);
    b.getInstallStep().dependOn(&fsw_inst.step);
    b.getInstallStep().dependOn(&fscli_inst.step);
    b.getInstallStep().dependOn(modules_step);
    full_step.dependOn(&core_inst.step);
    full_step.dependOn(&fsw_inst.step);
    full_step.dependOn(&fscli_inst.step);
    full_step.dependOn(modules_step);

    // One-command all-platform entry point (delegates to build/zig/build-all.sh).
    const all_argv: std.ArrayList([]const u8) = .empty;
    var all_argv_mut = all_argv;
    all_argv_mut.appendSlice(b.allocator, &.{ "sh", "build/zig/build-all.sh", "--zig", b.graph.zig_exe }) catch @panic("oom");
    if (b.option([]const u8, "fs-targets", "Comma-separated platform names for all-platforms (default: all matrix)")) |targets| {
        all_argv_mut.appendSlice(b.allocator, &.{ "--targets", targets }) catch @panic("oom");
    }
    const all_cmd = b.addSystemCommand(all_argv_mut.items);
    const all_step = b.step("all-platforms", "Build all platform targets into zig-out-<os>-<arch>/ via build/zig/build-all.sh");
    all_step.dependOn(&all_cmd.step);
}

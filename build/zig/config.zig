//! Target configuration tables and generated config-header rendering for the
//! Zig build.  See docs/zig-build.md (sections 4 and 5).

const std = @import("std");

pub const Def = struct {
    name: []const u8,
    value: []const u8,
};

pub const TargetTable = struct {
    os_name: []const u8,
    /// Common C flags for core + modules, matching the semantic subset of
    /// SWITCH_AM_CFLAGS / AM_CFLAGS in generated Makefiles.
    public_defines: []const []const u8,
    /// Core-only feature macros from CORE_CFLAGS / libfreeswitch_la_CFLAGS.
    core_defines: []const []const u8,
    /// C++ flags matching SWITCH_AM_CXXFLAGS (no C-only defines).
    cxx_defines: []const []const u8,
    /// APR platform defines (apr-1-config --cflags / apr_rules.mk).
    apr_defines: []const []const u8,
    /// Repository-relative include directories for core compilation.
    core_includes: []const []const u8,
    /// System include directories (e.g. Homebrew prefix on macOS).
    system_includes: []const []const u8,
    /// System library directories for plain (non-pkg-config) libraries.
    system_library_dirs: []const []const u8,
    /// Libraries resolved with pkg-config (name = pkg-config module).
    pkg_libs: []const []const u8,
    /// System libraries linked by name (no pkg-config file, or system libs).
    system_libs: []const []const u8,
    /// macOS frameworks.
    frameworks: []const []const u8,
    /// Config-header macro tables (switch_private.h / fspr_private.h).
    fs_config: []const Def,
    apr_config: []const Def,
    /// APR public fspr.h placeholder map (@arpa_ineth@ ...).
    apr_header_map: []const Def,
    /// macOS only: add the SDK's usr/include directory via -isystem.
    needs_macos_sdk: bool,
};

pub fn select(target: std.Target) *const TargetTable {
    return switch (target.os.tag) {
        .macos => &@import("targets/macos.zig").table,
        .linux => &@import("targets/linux.zig").table,
        else => @panic("Zig build: unsupported target OS (supported: macOS, Linux)"),
    };
}

pub fn readText(b: *std.Build, rel_path: []const u8) []const u8 {
    return readFile(b, rel_path);
}

fn readFile(b: *std.Build, rel_path: []const u8) []const u8 {
    return std.Io.Dir.cwd().readFileAlloc(
        b.graph.io,
        rel_path,
        b.allocator,
        .limited(1 << 20),
    ) catch |err| {
        std.log.err("Zig build: cannot read {s}: {t}", .{ rel_path, err });
        @panic("missing build input");
    };
}

fn replaceAll(alloc: std.mem.Allocator, text: []const u8, needle: []const u8, repl: []const u8) []const u8 {
    if (needle.len == 0) return text;
    var out: std.ArrayList(u8) = .empty;
    var rest = text;
    while (std.mem.indexOf(u8, rest, needle)) |pos| {
        out.appendSlice(alloc, rest[0..pos]) catch @panic("oom");
        out.appendSlice(alloc, repl) catch @panic("oom");
        rest = rest[pos + needle.len ..];
    }
    out.appendSlice(alloc, rest) catch @panic("oom");
    return out.items;
}

fn cEscape(alloc: std.mem.Allocator, text: []const u8) []const u8 {
    var out: std.ArrayList(u8) = .empty;
    for (text) |ch| {
        switch (ch) {
            '\\' => out.appendSlice(alloc, "\\\\") catch @panic("oom"),
            '"' => out.appendSlice(alloc, "\\\"") catch @panic("oom"),
            '\n' => out.appendSlice(alloc, "\\n") catch @panic("oom"),
            '\r' => out.appendSlice(alloc, "\\r") catch @panic("oom"),
            '\t' => out.appendSlice(alloc, "\\t") catch @panic("oom"),
            else => {
                if (ch < 0x20 or ch == 0x7f) {
                    const buf = std.fmt.allocPrint(alloc, "\\x{x:0>2}", .{ch}) catch @panic("oom");
                    out.appendSlice(alloc, buf) catch @panic("oom");
                } else {
                    out.append(alloc, ch) catch @panic("oom");
                }
            },
        }
    }
    return out.items;
}

fn lookupDef(defs: []const Def, name: []const u8) ?[]const u8 {
    for (defs) |d| {
        if (std.mem.eql(u8, d.name, name)) return d.value;
    }
    return null;
}

fn parseUndefDirective(line: []const u8) ?[]const u8 {
    // Match `#undef NAME` and `# undef NAME` (autoconf emits both forms),
    // only at column 0 so conditionally indented directives are kept verbatim.
    if (line.len < 2 or line[0] != '#') return null;
    var i: usize = 1;
    while (i < line.len and (line[i] == ' ' or line[i] == '\t')) : (i += 1) {}
    if (!std.mem.startsWith(u8, line[i..], "undef")) return null;
    i += "undef".len;
    if (i >= line.len or (line[i] != ' ' and line[i] != '\t')) return null;
    while (i < line.len and (line[i] == ' ' or line[i] == '\t')) : (i += 1) {}
    const rest = std.mem.trim(u8, line[i..], " \t\r");
    if (rest.len == 0) return null;
    const end = std.mem.indexOfAny(u8, rest, " \t") orelse rest.len;
    return rest[0..end];
}

/// Render an autoheader-style `.in` file: top-level `#undef NAME` lines are
/// replaced by `#define NAME value` when NAME is in `defs`, otherwise
/// `/* # undef NAME */`.
pub fn renderUndefHeader(
    b: *std.Build,
    template_rel: []const u8,
    defs: []const Def,
    prefix: []const u8,
) []const u8 {
    const text = readFile(b, template_rel);
    const trimmed = std.mem.trimEnd(u8, text, "\n");
    const escaped_prefix = cEscape(b.allocator, prefix);
    var out: std.ArrayList(u8) = .empty;
    var it = std.mem.splitScalar(u8, trimmed, '\n');
    while (it.next()) |line| {
        if (parseUndefDirective(line)) |name| {
            if (lookupDef(defs, name)) |raw_value| {
                const value = replaceAll(b.allocator, raw_value, "@PREFIX@", escaped_prefix);
                out.appendSlice(b.allocator, "#define ") catch @panic("oom");
                out.appendSlice(b.allocator, name) catch @panic("oom");
                if (value.len > 0) {
                    out.append(b.allocator, ' ') catch @panic("oom");
                    out.appendSlice(b.allocator, value) catch @panic("oom");
                }
                out.append(b.allocator, '\n') catch @panic("oom");
            } else {
                out.appendSlice(b.allocator, "/* # undef ") catch @panic("oom");
                out.appendSlice(b.allocator, name) catch @panic("oom");
                out.appendSlice(b.allocator, " */\n") catch @panic("oom");
            }
        } else {
            out.appendSlice(b.allocator, line) catch @panic("oom");
            out.append(b.allocator, '\n') catch @panic("oom");
        }
    }
    return out.items;
}

/// Replace every `@name@` placeholder found in `template_rel` using `defs`.
pub fn renderPlaceholders(b: *std.Build, template_rel: []const u8, defs: []const Def) []const u8 {
    var text = readFile(b, template_rel);
    for (defs) |d| {
        const needle = std.fmt.allocPrint(b.allocator, "@{s}@", .{d.name}) catch @panic("oom");
        text = replaceAll(b.allocator, text, needle, d.value);
    }
    // Fail loudly on unresolved @placeholder@ tokens instead of emitting a
    // broken header.
    var idx: usize = 0;
    while (std.mem.indexOfPos(u8, text, idx, "@")) |p| {
        const next = std.mem.indexOfPos(u8, text, p + 1, "@") orelse break;
        const name = text[p + 1 .. next];
        if (name.len > 0) {
            var valid = true;
            for (name) |ch| {
                if (!(std.ascii.isAlphanumeric(ch) or ch == '_')) {
                    valid = false;
                    break;
                }
            }
            if (valid) {
                std.log.err("Zig build: unresolved placeholder in {s}: @{s}@", .{ template_rel, name });
                @panic("unresolved config template placeholder");
            }
        }
        idx = p + 1;
    }
    return text;
}

fn is64Bit(target: std.Target) bool {
    return target.ptrBitWidth() == 64;
}

/// Render src/include/switch_am_config.h.in for the target.
pub fn renderAmConfig(b: *std.Build, target: std.Target, prefix: []const u8) []const u8 {
    var text = readFile(b, "src/include/switch_am_config.h.in");
    const a = b.allocator;
    // Mirrors the type/format selection in configure.ac lines 1136-1235.
    const darwin = target.os.tag == .macos;
    const lp64 = is64Bit(target);
    var long_value: []const u8 = "long long";
    var int64_fmt: []const u8 = "lld";
    var uint64_fmt: []const u8 = "llu";
    var size_t_fmt: []const u8 = if (lp64) "lu" else "u";
    var ssize_t_fmt: []const u8 = if (lp64) "ld" else "d";
    if (lp64) {
        long_value = "long";
        int64_fmt = "ld";
        uint64_fmt = "lu";
        if (darwin) {
            long_value = "long long";
            int64_fmt = "lld";
            uint64_fmt = "llu";
            size_t_fmt = "lu";
            ssize_t_fmt = "ld";
        } else {
            // configure.ac maps 8-byte size_t/ssize_t to the long format.
            size_t_fmt = "ld";
            ssize_t_fmt = "ld";
        }
    }
    text = replaceAll(a, text, "@short_value@", "short");
    text = replaceAll(a, text, "@int_value@", "int");
    text = replaceAll(a, text, "@long_value@", long_value);
    text = replaceAll(a, text, "@size_t_value@", "size_t");
    text = replaceAll(a, text, "@ssize_t_value@", "ssize_t");
    text = replaceAll(a, text, "@voidp_size@", if (lp64) "8" else "4");
    text = replaceAll(a, text, "@prefix@", cEscape(a, prefix));
    text = replaceAll(a, text, "@ssize_t_fmt@", std.fmt.allocPrint(a, "#define SWITCH_SSIZE_T_FMT \"{s}\"", .{ssize_t_fmt}) catch @panic("oom"));
    text = replaceAll(a, text, "@size_t_fmt@", std.fmt.allocPrint(a, "#define SWITCH_SIZE_T_FMT \"{s}\"", .{size_t_fmt}) catch @panic("oom"));
    text = replaceAll(a, text, "@int64_t_fmt@", std.fmt.allocPrint(a, "#define SWITCH_INT64_T_FMT \"{s}\"", .{int64_fmt}) catch @panic("oom"));
    text = replaceAll(a, text, "@uint64_t_fmt@", std.fmt.allocPrint(a, "#define SWITCH_UINT64_T_FMT \"{s}\"", .{uint64_fmt}) catch @panic("oom"));
    return text;
}

pub const VersionInfo = struct {
    major: []const u8,
    minor: []const u8,
    micro: []const u8,
    revision: []const u8,
    revision_human: []const u8,
};

fn findAcSubst(configure_ac: []const u8, key: []const u8) ?[]const u8 {
    var pos: usize = 0;
    while (std.mem.indexOfPos(u8, configure_ac, pos, "AC_SUBST(")) |p| {
        const rest = configure_ac[p + "AC_SUBST(".len ..];
        if (std.mem.startsWith(u8, rest, key)) {
            const after = rest[key.len..];
            if (std.mem.startsWith(u8, after, ", [")) {
                const start = p + "AC_SUBST(".len + key.len + ", [".len;
                const end = std.mem.indexOfPos(u8, configure_ac, start, "]") orelse return null;
                return configure_ac[start..end];
            }
        }
        pos = p + "AC_SUBST(".len;
    }
    return null;
}

fn gitOutput(b: *std.Build, argv: []const []const u8) ?[]const u8 {
    const res = b.runFallible(argv, .{ .stderr_behavior = .ignore, .stdout_limit = .limited(4096) });
    return switch (res) {
        .success => |stdout| std.mem.trim(u8, stdout, " \t\r\n"),
        else => null,
    };
}

fn formatUtc(alloc: std.mem.Allocator, epoch: i64, compact: bool) []const u8 {
    const secs: u64 = if (epoch < 0) 0 else @intCast(epoch);
    const es = std.time.epoch.EpochSeconds{ .secs = secs };
    const day = es.getEpochDay();
    const yd = day.calculateYearDay();
    const md = yd.calculateMonthDay();
    const ds = es.getDaySeconds();
    if (compact) {
        return std.fmt.allocPrint(alloc, "{d:0>4}{d:0>2}{d:0>2}T{d:0>2}{d:0>2}{d:0>2}Z", .{
            yd.year,              md.month.numeric(),      md.day_index + 1,
            ds.getHoursIntoDay(), ds.getMinutesIntoHour(), ds.getSecondsIntoMinute(),
        }) catch @panic("oom");
    }
    return std.fmt.allocPrint(alloc, "{d:0>4}-{d:0>2}-{d:0>2} {d:0>2}:{d:0>2}:{d:0>2}Z", .{
        yd.year,              md.month.numeric(),      md.day_index + 1,
        ds.getHoursIntoDay(), ds.getMinutesIntoHour(), ds.getSecondsIntoMinute(),
    }) catch @panic("oom");
}

pub fn versionInfo(b: *std.Build) VersionInfo {
    const a = b.allocator;
    const ac = readFile(b, "configure.ac");
    const major = findAcSubst(ac, "SWITCH_VERSION_MAJOR") orelse "1";
    const minor = findAcSubst(ac, "SWITCH_VERSION_MINOR") orelse "11";
    const micro = findAcSubst(ac, "SWITCH_VERSION_MICRO") orelse "6-dev";

    var revision: []const u8 = "";
    var revision_human: []const u8 = "";
    if (gitOutput(b, &.{ "git", "log", "-n1", "--format=%ct", "HEAD" })) |date_str| {
        if (gitOutput(b, &.{ "git", "rev-list", "-n1", "--abbrev=10", "--abbrev-commit", "HEAD" })) |short10| {
            if (gitOutput(b, &.{ "git", "rev-list", "-n1", "--abbrev=7", "--abbrev-commit", "HEAD" })) |short7| {
                if (std.fmt.parseInt(i64, date_str, 10)) |epoch| {
                    revision = std.fmt.allocPrint(a, "+git~{s}~{s}", .{
                        formatUtc(a, epoch, true),
                        short10,
                    }) catch @panic("oom");
                    revision_human = std.fmt.allocPrint(a, "git {s} {s}", .{
                        short7,
                        formatUtc(a, epoch, false),
                    }) catch @panic("oom");
                } else |_| {}
            }
        }
    }

    return .{
        .major = major,
        .minor = minor,
        .micro = micro,
        .revision = revision,
        .revision_human = revision_human,
    };
}

pub fn renderVersionHeader(b: *std.Build, info: VersionInfo) []const u8 {
    const a = b.allocator;
    var text = readFile(b, "src/include/switch_version.h.template");
    text = replaceAll(a, text, "@SWITCH_VERSION_MAJOR@", info.major);
    text = replaceAll(a, text, "@SWITCH_VERSION_MINOR@", info.minor);
    text = replaceAll(a, text, "@SWITCH_VERSION_MICRO@", info.micro);
    text = replaceAll(a, text, "@SWITCH_VERSION_REVISION@", info.revision);
    text = replaceAll(a, text, "@SWITCH_VERSION_REVISION_HUMAN@", info.revision_human);
    return text;
}

pub fn renderEslConfig(b: *std.Build, have_libedit: bool) []const u8 {
    _ = b;
    if (have_libedit) {
        // Matches the reference macOS esl_config_auto.h (libedit in SDK).
        return "#define HAVE_LIBEDIT 1\n" ++
            "#define HAVE_DECL_EL_PROMPT_ESC 1\n" ++
            "#define HAVE_DECL_EL_REFRESH 1\n" ++
            "#define HAVE_EL_WSET 1\n";
    }
    return "/* no libedit: fs_cli has no line editing/history (-x still works) */\n";
}

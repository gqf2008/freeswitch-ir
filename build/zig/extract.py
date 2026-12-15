#!/usr/bin/env python3
"""Regenerate build/zig/sources.zig, modules.zig and target macro tables.

Source of truth is the in-tree autotools metadata (Makefile.am files and
build-outputs.mk).  It never embeds absolute build-machine paths: all paths are
normalised to repository-root relative paths.

Usage:
  python3 build/zig/extract.py --sources
  python3 build/zig/extract.py --modules
  python3 build/zig/extract.py --target-config macos --tree . \
      --configure-prefix "$PWD/OUT" \
      --switch-private src/include/switch_private.h \
      --fspr-private libs/apr/include/arch/unix/fspr_private.h \
      --fspr-public libs/apr/include/fspr.h
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

def zstr(s):
    out = []
    for ch in s:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif ord(ch) < 0x20 or ord(ch) == 0x7f:
            out.append("\\x%02x" % ord(ch))
        else:
            out.append(ch)
    return "".join(out)

def zig_str_array(items):
    if not items:
        return "&[_][]const u8{}"
    if len(items) == 1:
        return '&[_][]const u8{"%s"}' % zstr(items[0])
    return "&[_][]const u8{ %s }" % ", ".join('"%s"' % zstr(x) for x in items)

def read_lines(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()

def logical_lines(lines):
    """Join backslash continuations, keep (prefix_count, content) for conditionals."""
    out = []
    buf = ""
    for raw in lines:
        if raw.endswith("\\"):
            buf += raw[:-1] + " "
            continue
        out.append(buf + raw)
        buf = ""
    if buf:
        out.append(buf)
    return out

def parse_make_assignments(path, truth=None):
    """Return dict var -> list of tokens from NAME = / += assignments.

    Simple conditional evaluation: 'if COND' / 'else' / 'endif' blocks are
    honoured using `truth` (unknown conditions default to False so that
    external-SDK branches do not leak into the portable manifest).
    """
    truth = truth or {}
    result = {}
    active = [True]
    seen_else = []
    if not os.path.exists(path):
        return result
    for line in logical_lines(read_lines(path)):
        s = line.strip()
        if s.startswith("if "):
            cond = s[3:].strip()
            active.append(bool(truth.get(cond, False)))
            seen_else.append(False)
            continue
        if s == "else" or s.startswith("else "):
            if active:
                top = active.pop()
                was_else = seen_else.pop()
                # invert condition branch
                active.append(not top if not was_else else top)
                # for the common `if C ... else ... endif`, top is the
                # condition value; flip it; nested else branches are rare
                seen_else.append(True)
            continue
        if s == "endif":
            if active:
                active.pop()
            if seen_else:
                seen_else.pop()
            continue
        if not all(active):
            continue
        m = re.match(r"^([A-Za-z_][A-Za-z0-9_]*)\s*(\+?=)\s*(.*)$", line)
        if not m:
            continue
        name, op, value = m.group(1), m.group(2), m.group(3)
        toks = [t for t in value.split() if t]
        if op == "+=":
            result.setdefault(name, []).extend(toks)
        else:
            result[name] = toks
    return result

def normalize_repo_path(p):
    if p.startswith("$(switch_srcdir)/"):
        p = p[len("$(switch_srcdir)/"):]
    elif p.startswith("$(top_srcdir)/"):
        p = p[len("$(top_srcdir)/"):]
    p = p.replace("$(ESL_DIR)", "libs/esl")
    if os.path.isabs(p) or "$(" in p or "${" in p:
        return None
    norm = os.path.normpath(p)
    if norm == ".." or norm.startswith("../"):
        return None
    return norm

def write_atomic(path, text):
    tmp = path + ".tmp.%d" % os.getpid()
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(text)
    os.replace(tmp, path)

def emit_sources():
    top = parse_make_assignments(
        os.path.join(ROOT, "Makefile.am"),
        truth={"ENABLE_CPP": True, "ENABLE_LIBYUV": False, "ENABLE_LIBVPX": False},
    )
    core_c, core_cpp = [], []
    for tok in top.get("libfreeswitch_la_SOURCES", []):
        # conditional statement leaked by simple parser is filtered by suffix
        if tok.endswith(".c") or tok.endswith(".cpp"):
            if tok.endswith(".cpp"):
                core_cpp.append(normalize_repo_path(tok))
            else:
                core_c.append(normalize_repo_path(tok))
    core_c = list(dict.fromkeys([x for x in core_c if x]))
    core_cpp = list(dict.fromkeys([x for x in core_cpp if x]))

    top_yuv = parse_make_assignments(
        os.path.join(ROOT, "Makefile.am"),
        truth={"ENABLE_CPP": True, "ENABLE_LIBYUV": True, "ENABLE_LIBVPX": False},
    )
    yuv = []
    for tok in top_yuv.get("libfreeswitch_libyuv_la_SOURCES", []):
        if tok.endswith(".cc") or tok.endswith(".cpp"):
            yuv.append(normalize_repo_path(tok))
    yuv = list(dict.fromkeys([x for x in yuv if x]))

    # libs/apr/build-outputs.mk: unix platform objects, same filter as old toolchain
    apr_keep = (
        "passwd/", "strings/", "tables/", "atomic/unix/", "dso/unix/",
        "file_io/unix/", "locks/unix/", "memory/unix/", "misc/unix/",
        "network_io/unix/", "poll/unix/", "shmem/unix/", "support/unix/",
        "threadproc/unix/", "time/unix/", "user/unix/", "mmap/unix/",
        "random/unix/",
    )
    apr = []
    bo = os.path.join(ROOT, "libs/apr/build-outputs.mk")
    for line in read_lines(bo):
        m = re.match(r"^OBJECTS_[A-Za-z_0-9]+\s*=\s*(.*)", line)
        if not m:
            continue
        for t in m.group(1).split():
            if t.endswith(".lo") and t.startswith(apr_keep):
                apr.append(t[:-3] + ".c")
    apr = list(dict.fromkeys(apr))

    esl = []
    esl_assign = parse_make_assignments(os.path.join(ROOT, "libs/esl/Makefile.am"))
    for tok in esl_assign.get("libesl_la_SOURCES", []):
        if tok.endswith(".c"):
            esl.append("libs/esl/" + tok)
    esl = list(dict.fromkeys(esl))

    headers = []
    for tok in top.get("library_include_HEADERS", []):
        if tok.endswith(".h"):
            headers.append(normalize_repo_path(tok))
    headers = list(dict.fromkeys([x for x in headers if x]))

    test_headers = []
    for tok in top.get("library_includetest_HEADERS", []):
        if tok.endswith(".h"):
            test_headers.append(normalize_repo_path(tok))
    test_headers = list(dict.fromkeys([x for x in test_headers if x]))

    # Copy the tracked APR headers into a generated shadow tree so quoted
    # includes (e.g. fspr_arch_*.h -> "fspr_private.h") always resolve to our
    # generated headers, never to stale autotools outputs in the source tree.
    apr_headers = []
    apr_inc_root = os.path.join(ROOT, "libs/apr/include")
    for dirpath, dirnames, filenames in os.walk(apr_inc_root):
        dirnames.sort()
        for fn in sorted(filenames):
            if not fn.endswith(".h"):
                continue
            full = os.path.join(dirpath, fn)
            rel = os.path.relpath(full, apr_inc_root).replace(os.sep, "/")
            if rel in ("fspr.h", "arch/unix/fspr_private.h"):
                continue
            apr_headers.append(rel)
    apr_headers = list(dict.fromkeys(apr_headers))

    out = []

    def emit_array(name, items, comment=""):
        if comment:
            out.append("// " + comment)
        out.append("pub const %s = [_][]const u8{" % name)
        for it in items:
            out.append('    "%s",' % zstr(it))
        out.append("};")
        out.append("")

    out.append("//! 由 build/zig/extract.py --sources 机械提取，勿手改。")
    out.append("//! 来源：Makefile.am / libs/apr/build-outputs.mk / libs/esl/Makefile.am。")
    out.append("")
    emit_array("core_sources", core_c, "libfreeswitch_la_SOURCES (.c)，仓库根相对路径")
    emit_array("core_cpp_sources", core_cpp, "libfreeswitch_la_SOURCES (.cpp)，ENABLE_CPP")
    emit_array("libyuv_sources", yuv, "libfreeswitch_libyuv_la_SOURCES (.cc)")
    emit_array("apr_sources", apr, "APR unix 对象（相对 libs/apr）")
    emit_array("esl_sources", esl, "libesl_la_SOURCES (.c)，仓库根相对路径")
    emit_array("public_headers", headers, "library_include_HEADERS（安装到 include/freeswitch）")
    emit_array("public_test_headers", test_headers, "library_includetest_HEADERS（安装到 include/freeswitch/test）")
    emit_array("apr_headers", apr_headers, "APR 头文件（相对 libs/apr/include；复制到生成 shadow 树）")
    write_atomic(os.path.join(ROOT, "build/zig/sources.zig"), "\n".join(out))
    print("sources.zig: core=%d cpp=%d yuv=%d apr=%d esl=%d" %
          (len(core_c), len(core_cpp), len(yuv), len(apr), len(esl)))

def resolve_module_tokens(toks, varmap, mod_rel_dir, pkg_vars):
    """Expand $(VAR) references and normalise -I paths to repo-relative paths."""
    def expand(tok, depth=0):
        if depth > 4:
            return [tok]
        m = re.search(r"\$\(([A-Za-z_][A-Za-z0-9_]*)\)", tok)
        if not m:
            return [tok]
        name = m.group(1)
        if name == "AM_CFLAGS":
            return []
        if name == "openssl_CFLAGS":
            return []
        if name == "openssl_LIBS":
            return ["-lssl", "-lcrypto"]
        val = varmap.get(name)
        if val is None and name.endswith("_LIBS") and name[:-5] in pkg_vars:
            pkg = pkg_vars[name[:-5]]
            pkg_first = pkg.split()[0] if pkg else pkg
            # Optional dependencies are only present if pkg-config can find
            # them on the extraction host; otherwise configure leaves *_LIBS
            # empty.  Keep the manifest honest about that.
            have_pkg = True
            if shutil.which("pkg-config"):
                try:
                    have_pkg = subprocess.run(
                        ["pkg-config", "--exists", pkg_first],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
                    ).returncode == 0
                except OSError:
                    have_pkg = True
            if not have_pkg:
                return []
            libname = {
                "libcurl": "curl",
                "libsrtp2": "srtp2",
                "libpcre2-8": "pcre2-8",
                "libpng": "png16",
                "freetype2": "freetype",
                "openssl": "ssl",
                "libedit": "edit",
            }.get(pkg_first, pkg_first)
            val = ["-l" + libname]
        if val is None:
            # unknown configure substitution: drop instead of leaking make syntax
            return []
        out = []
        for part in val:
            expanded = expand(tok.replace(m.group(0), part), depth + 1)
            out.extend(expanded)
        return out

    out = []
    for tok in toks:
        for t in expand(tok):
            if not t or t == "\\" or t == "$(AM_CFLAGS)":
                continue
            if "$(" in t or "${" in t:
                continue
            if t.startswith("-I"):
                path = t[2:]
                if "$(" in path or "${" in path:
                    continue
                if path in (".", ""):
                    out.append("-I" + mod_rel_dir)
                elif path.startswith("@ROOT@/"):
                    out.append("-I" + os.path.normpath(path[len("@ROOT@/"):]))
                elif os.path.isabs(path):
                    out.append("-I" + path)
                else:
                    norm = os.path.normpath(os.path.join(mod_rel_dir, path))
                    if norm.startswith(".."):
                        continue
                    out.append("-I" + norm)
            elif t.startswith("-D") or t.startswith("-U"):
                out.append(t)
            elif t in ("-lm", "-lpthread", "-ldl", "-lrt", "-lresolv"):
                out.append(t)
            elif t.startswith("-l"):
                out.append(t)
            # ignore non-portable compiler/linker flags (-shared, -module, etc.)
    return list(dict.fromkeys(out))

def emit_modules():
    # pkg-config variables declared in configure.ac: PKG_CHECK_MODULES([NAME], [pkg ...])
    pkg_vars = {}
    ca = os.path.join(ROOT, "configure.ac")
    for line in read_lines(ca):
        m = re.search(r"PKG_CHECK_MODULES\(\[?([A-Za-z0-9_]+)\]?\s*,\s*\[?([^]\s,]+)", line)
        if m:
            pkg_vars[m.group(1)] = m.group(2)

    default_truth = {
        "HAVE_SNDFILE": True,
        "ENABLE_CPP": True,
        # Modules may gate Linux/TLS sources behind conditional blocks;
        # non-Linux compile units are themselves target-guarded in source.
        "ISLINUX": True,
        "HAVE_TLS": True,
    }

    entries = []
    cats = sorted(d for d in glob.glob(os.path.join(ROOT, "src/mod", "*")) if os.path.isdir(d))
    for catdir in cats:
        cat = os.path.basename(catdir)
        if cat == "sdk":
            continue
        for moddir in sorted(glob.glob(os.path.join(catdir, "*"))):
            name = os.path.basename(moddir)
            if not name.startswith("mod_"):
                continue
            mod_rel = os.path.relpath(moddir, ROOT)
            ma = os.path.join(moddir, "Makefile.am")
            # Module-local assignments plus top-level Makefile.am variables.
            varmap = {
                "switch_srcdir": ["@ROOT@"],
                "top_srcdir": ["@ROOT@"],
                "switch_builddir": ["@ROOT@"],
            }
            top_assign = parse_make_assignments(os.path.join(ROOT, "Makefile.am"), default_truth)
            for k, v in top_assign.items():
                varmap.setdefault(k, v)
            local = parse_make_assignments(ma, default_truth)
            for k, v in local.items():
                varmap[k] = v

            def var_tokens(prefix):
                toks = []
                # main variable and wrapper lib*mod_la_* variables
                for k, v in local.items():
                    if k == prefix + "_SOURCES":
                        toks.extend(v)
                return toks

            files = []
            for tok in var_tokens(name + "_la"):
                if tok.endswith((".c", ".cc", ".cpp")):
                    norm = None
                    if tok.startswith(("$(switch_srcdir)/", "$(top_srcdir)/", "/")):
                        norm = normalize_repo_path(tok)
                    else:
                        cand_mod = os.path.normpath(os.path.join(mod_rel, tok))
                        cand_root = normalize_repo_path(tok)
                        if os.path.exists(os.path.join(ROOT, cand_mod)):
                            norm = cand_mod
                        elif cand_root and os.path.exists(os.path.join(ROOT, cand_root)):
                            norm = cand_root
                        elif not tok.startswith(("src/", "libs/")):
                            norm = cand_mod if not cand_mod.startswith("..") else None
                    if norm:
                        files.append(norm)
            if not files:
                for k, v in local.items():
                    if re.match(r"^lib\w*mod_la_SOURCES$", k):
                        for tok in v:
                            if tok.endswith((".c", ".cc", ".cpp")):
                                cand_mod = os.path.normpath(os.path.join(mod_rel, tok))
                                cand_root = normalize_repo_path(tok)
                                if os.path.exists(os.path.join(ROOT, cand_mod)):
                                    files.append(cand_mod)
                                elif cand_root and os.path.exists(os.path.join(ROOT, cand_root)):
                                    files.append(cand_root)
                                elif not tok.startswith(("src/", "libs/")):
                                    files.append(cand_mod)
            files = list(dict.fromkeys(files))

            cflag_toks = []
            for k, v in local.items():
                if k in (name + "_la_CFLAGS",) or re.match(r"^lib\w*mod_la_CFLAGS$", k):
                    cflag_toks.extend(v)
            # AM_CFLAGS common is provided by target table
            cflags = resolve_module_tokens(cflag_toks, varmap, mod_rel, pkg_vars)

            lib_toks = []
            for k, v in local.items():
                if k.endswith("_la_LIBADD") or k.endswith("_la_LDFLAGS"):
                    if k.startswith(name + "_la_") or re.match(r"^lib\w*mod_la_", k):
                        lib_toks.extend(v)
            lib_flags = resolve_module_tokens(lib_toks, varmap, mod_rel, pkg_vars)
            ext_libs = []
            for f in lib_flags:
                if f.startswith("-l") and len(f) > 2:
                    ext_libs.append(f[2:])
            # core libs are already linked into libfreeswitch; keep module-only libs
            for drop in ("freeswitch", "m", "pthread", "dl", "rt", "resolv"):
                if drop in ext_libs:
                    ext_libs.remove(drop)
            ext_libs = list(dict.fromkeys(ext_libs))
            extra_flags = [f for f in cflags if not f.startswith("-l")]

            entries.append({
                "name": name,
                "category": cat,
                "files": files,
                "cflags": extra_flags,
                "ext_libs": ext_libs,
            })

    out = []
    out.append("//! 由 build/zig/extract.py --modules 机械提取，勿手改。")
    out.append("//! 来源：src/mod/*/mod_*/Makefile.am。")
    out.append("")
    out.append("pub const Module = struct {")
    out.append("    name: []const u8,")
    out.append("    category: []const u8,")
    out.append("    files: []const []const u8, // 仓库根相对路径")
    out.append("    cflags: []const []const u8, // 模块专属编译项（已含 -I/-D，不含公共 AM_CFLAGS）")
    out.append("    ext_libs: []const []const u8, // 模块需要额外链接的系统库")
    out.append("};")
    out.append("")
    out.append("pub const all = [_]Module{")
    for e in entries:
        out.append("    .{")
        out.append('        .name = "%s",' % zstr(e["name"]))
        out.append('        .category = "%s",' % zstr(e["category"]))
        out.append("        .files = %s," % zig_str_array(e["files"]))
        out.append("        .cflags = %s," % zig_str_array(e["cflags"]))
        out.append("        .ext_libs = %s," % zig_str_array(e["ext_libs"]))
        out.append("    },")
    out.append("};")
    out.append("")
    write_atomic(os.path.join(ROOT, "build/zig/modules.zig"), "\n".join(out))
    print("modules.zig: %d modules" % len(entries))

def extract_defines(header_path, prefix_placeholder=None, configure_prefix=None):
    """Extract active #define lines from a configured autoconf header.

    Only top-level defines and the autoheader extension-macro form
    `#ifndef NAME / # define NAME 1 / #endif` are active for this target;
    defines inside other conditional blocks (e.g. WORDS_BIGENDIAN under
    __BIG_ENDIAN__, BEOS_R5/BEOS_BONE) are not target defines.
    """
    defs = []
    cond_stack = []  # (kind, name); kind in {"ifndef", "other", "else"}
    for line in read_lines(header_path):
        st = line.strip()
        if re.match(r"^#\s*ifndef\b", st):
            m = re.match(r"^#\s*ifndef\s+([A-Za-z_][A-Za-z0-9_]*)", st)
            cond_stack.append(("ifndef", m.group(1) if m else ""))
            continue
        if re.match(r"^#\s*if(n?def)?\b", st):
            cond_stack.append(("other", ""))
            continue
        if re.match(r"^#\s*else\b", st):
            if cond_stack:
                cond_stack[-1] = ("else", "")
            continue
        if re.match(r"^#\s*endif\b", st):
            if cond_stack:
                cond_stack.pop()
            continue
        # `# define NAME value` (one space) is autoconf's extension-macro
        # form; `#  define` is indented inside conditional blocks and is not
        # a target define.
        m = re.match(r"^#(?: )?define\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s+(.*?))?\s*$", line)
        if not m:
            continue
        name, val = m.group(1), (m.group(2) or "").strip()
        active = False
        if not cond_stack:
            active = True
        elif len(cond_stack) == 1 and cond_stack[0][0] == "ifndef" and cond_stack[0][1] == name:
            active = True
        if not active:
            continue
        if val == "":
            val = "1"
        if name in ("SWITCH_VERSION_H", "SWITCH_AM_CONFIG_H", "SWITCH_PRIVATE_H"):
            continue
        if prefix_placeholder and name.startswith("SWITCH_") and "_DIR" in name:
            if configure_prefix and configure_prefix in val:
                val = val.replace(configure_prefix, "@PREFIX@")
            elif "/OUT/" in val:
                val = val.replace(val[val.index('"'):val.rindex('"') + 1],
                                  '"@PREFIX@' + val[val.index('"') + 1:val.rindex('"')].split("/OUT", 1)[1] + '"')
        defs.append((name, val))
    return defs

def emit_def_array(out, name, defs):
    out.append("pub const %s = [_]Def{" % name)
    for n, v in defs:
        out.append('    .{ .name = "%s", .value = "%s" },' % (zstr(n), zstr(v)))
    out.append("};")
    out.append("")

def extract_placeholders(template_path, generated_path):
    tpl = read_lines(template_path)
    gen = read_lines(generated_path)
    if len(tpl) != len(gen):
        raise SystemExit("placeholder map: line count mismatch %s (%d) vs %s (%d)" %
                         (template_path, len(tpl), generated_path, len(gen)))
    out = []
    seen = set()
    for a, b in zip(tpl, gen):
        ph = re.findall(r"@[A-Za-z0-9_]+@", a)
        if not ph:
            continue
        pat = re.escape(a)
        for p in ph:
            pat = pat.replace(re.escape(p), "(.+?)", 1)
        m = re.match("^" + pat.replace("\\ ", "\\s+") + "$", b)
        if not m:
            continue
        for p, v in zip(ph, m.groups()):
            name = p[1:-1]
            if name not in seen:
                seen.add(name)
                out.append((name, v))
    allph = set(re.findall(r"@[A-Za-z0-9_]+@", "\n".join(tpl)))
    missing = [p for p in sorted(allph) if p[1:-1] not in seen]
    if missing:
        raise SystemExit("placeholder map: unresolved %s" % missing)
    return out

def emit_target_config(osname, switch_private, fspr_private, fspr_public=None, fspr_public_in=None, configure_prefix=None):
    sp = extract_defines(switch_private, prefix_placeholder=True, configure_prefix=configure_prefix)
    fp = extract_defines(fspr_private)
    out = []
    out.append("//! %s target 表：由 build/zig/extract.py --target-config 从真实" % osname)
    out.append("//! configure 产物提取配置头宏表；公共 flags/库清单按本文件注释来源维护。")
    out.append("")
    out.append('const Def = @import("../config.zig").Def;')
    out.append("")
    emit_def_array(out, "fs_config", sp)
    emit_def_array(out, "apr_config", fp)
    if fspr_public and fspr_public_in:
        pm = extract_placeholders(fspr_public_in, fspr_public)
        emit_def_array(out, "apr_header_map", pm)
    else:
        out.append("pub const apr_header_map = [_]Def{};")
        out.append("")
    path = os.path.join(ROOT, "build", "zig", "targets", osname + "_macros.zig")
    write_atomic(path, "\n".join(out))
    print("%s_macros.zig: fs=%d apr=%d" % (osname, len(sp), len(fp)))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sources", action="store_true")
    ap.add_argument("--modules", action="store_true")
    ap.add_argument("--target-config", choices=["macos", "linux"])
    ap.add_argument("--tree", default=ROOT)
    ap.add_argument("--switch-private", default=None)
    ap.add_argument("--fspr-private", default=None)
    ap.add_argument("--fspr-public", default=None)
    ap.add_argument("--fspr-public-in", default=None)
    ap.add_argument("--configure-prefix", default=None)
    args = ap.parse_args()
    if args.sources:
        emit_sources()
    if args.modules:
        emit_modules()
    if args.target_config:
        tree = os.path.abspath(args.tree)
        sp = args.switch_private or os.path.join(tree, "src/include/switch_private.h")
        fp = args.fspr_private or os.path.join(tree, "libs/apr/include/arch/unix/fspr_private.h")
        fpub = args.fspr_public or os.path.join(tree, "libs/apr/include/fspr.h")
        fpubin = args.fspr_public_in or os.path.join(ROOT, "libs/apr/include/fspr.h.in")
        emit_target_config(args.target_config, sp, fp, fpub, fpubin, args.configure_prefix)

if __name__ == "__main__":
    main()

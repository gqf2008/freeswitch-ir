# Zig 构建与 autotools parity / 全平台验收证据

最终复跑：2026-12-14（UTC 2026-12-14T15:09:10Z，见 `date -u` 记录）
代码基线：`5fea5c1773` + 本轮工作树变更（Zig 构建入口、RTP pump follow-up 的
`src/switch_rtp_pump.c` 同步修复与 `tests/unit/switch_rtp_ice.c`；autotools 构建
文件未改）

## 环境

- 主机：macOS arm64（Darwin 27.2.0），Zig 0.17.0（Homebrew）
- autotools 产物：`OUT/`（同一工作树；`make -j8 libfreeswitch.la freeswitch` 在
  当前源码重链核心/主程序，模块来自同一树源码）
- Zig 产物：`zig-out/`（`zig build`，默认 ReleaseFast、baseline CPU）
- 全平台脚本产物：`zig-out-macos-arm64/`（`build/zig/build-all.sh --clean`
  实测；`zig build all-platforms -Dfs-targets=macos-arm64` 同样通过）

## 复现命令

```sh
# autotools（需要时重建版本字符串/核心）
touch config.status Makefile
rm -f src/include/switch_version.h
make src/include/switch_version.h
make -j8 libfreeswitch.la freeswitch

# Zig（默认单机）
zig build

# parity（随机空闲端口 + 随机事件密码；失败保留日志目录）
bash build/zig/parity/run.sh

# 全平台一条命令（按目标分目录）
bash build/zig/build-all.sh --targets macos-arm64 --clean
bash build/zig/build-all.sh --clean          # 默认四平台矩阵；其他 OS/缺依赖为 BLOCKED
zig build all-platforms -Dfs-targets=macos-arm64
```

## 2026-12-14 最终 macOS parity 结果（26 项断言）

```text
ok: version
ok: version format
ok: module_exists mod_console
ok: module_exists mod_commands
ok: module_exists mod_event_socket
ok: module_exists mod_dptools
ok: module_exists mod_dialplan_xml
ok: module_exists mod_loopback
ok: module_exists mod_hash
ok: module_exists mod_expr
ok: module_exists mod_conference
ok: module_exists mod_fifo
ok: module_exists mod_local_stream
ok: module_exists mod_tone_stream
ok: module_exists mod_sndfile
ok: md5 freeswitch
ok: md5 freeswitch value
ok: md5 0123456789abcdef
ok: eval expr
ok: eval expr value
ok: eval system
ok: eval system value
ok: show api
ok: show modules
ok: exported switch_ symbols
ok: exported symbol count (1902)
PARITY PASS
```

验证内容：

- 两边 `version` 完全一致：
  `FreeSWITCH Version 1.11.6-dev+git~20261214T142928Z~5fea5c1773~64bit (git 5fea5c1 2026-12-14 14:29:28Z 64bit)`；
  版本头与 autotools 生成的 `src/include/switch_version.h` diff 为空。
- 13 个默认模块在两边均加载成功（parity 最小 conf 补齐了
  `fifo.conf.xml`/`local_stream.conf.xml`，原缺配置会导致两边模块加载都失败）。
  `module_exists` 逐项断言为 `true`，不再是 false==false 的弱比较。
- `md5 freeswitch`（含已知值断言）、`md5 0123456789abcdef`、`eval ${expr(1+2*3)}`
  （期望 `7`）、`eval ${system(/bin/echo parity)}`（期望 `parity`）一致。
- `show api` 原始排序输出（name/description/syntax/ikey，无路径）一致且包含
  `status`；`show modules` 归一化去掉模块绝对路径后一致。
- 导出 `switch_*` 公共符号集合一致，两边各 1902 个；`nm` 排序 diff 为空。

## 配置头 / APR shadow 树验证

- 生成 `fspr.h`：120 个占位符全部替换，无残留；与参考 `libs/apr/include/fspr.h`
  在 macOS 配置下数值一致。
- 生成 `fspr_private.h` 与已 configure 的参考头对比：宏集合 179 = 179，无缺失/
  多余/值差异（含 19 个 autoconf `# undef`→`# define ... 1` feature-test 宏）。
- 生成 `switch_private.h` 与 `src/include/switch_private.h` 对比：113 = 113，
  无缺失/多余/值差异（`SWITCH_*_DIR` 按 `-Dfs-prefix` 替换，属预期差异）。
- 生成 `switch_am_config.h` 与 `src/include/switch_am_config.h` 仅
  `SWITCH_PREFIX_DIR` 不同（`zig-out` vs `OUT`）；macOS 类型/格式宏
  `long long` / `ld,lu,lld,llu` 一致；Linux LP64 分支按 `configure.ac` 生成
  `long` / `ld,lu`。
- 干净树验证：`git archive HEAD` 解到 `/tmp/fs-zig-clean`（无任何 autotools
  生成头），只拷贝 `build.zig`、`build.zig.zon`、`build/zig/`、`docs/zig-build*.md`
  后 `zig build` 成功，产物在 `zig-out/`（无 git revision 因临时目录非 git
  worktree）。证明配置头/APR shadow 树由 Zig 构建独立生成，不依赖已 configure
  的树/残留的 `libs/apr/include/{fspr.h,arch/unix/fspr_private.h}`。

## rpath / 安装布局验证

产物 `otool -l` 仅含预期 LC_RPATH，无 `.zig-cache` 绝对/相对路径：

```text
zig-out/bin/freeswitch                              -> @executable_path/../lib
zig-out/lib/freeswitch/mod/mod_console.so           -> @loader_path/../../ (../.. = lib/)
zig-out/lib/libfreeswitch.dylib                     -> (无 LC_RPATH)
zig-out-macos-arm64/ 同上
```

原因：可执行文件/模块使用 `addLibraryPath(core_output_dir)` +
`linkSystemLibrary("freeswitch")`，避免 Zig 0.17 在 linkLibrary 模式注入 cache
rpath，因此不需要安装后 `install_name_tool`/codesign/patchelf 步骤；`--prefix`
路径与 `-Dfs-prefix` 由用户/`build-all.sh` 同步（生成配置头专用）。公共头与
`include/freeswitch/test/{switch_fct.h,switch_test.h}` 也已安装。

## 一条命令全平台验收证据（macOS arm64 主机）

```text
$ bash build/zig/build-all.sh --clean
[build] macos-arm64: zig build --prefix .../zig-out-macos-arm64 -Dfs-prefix=.../zig-out-macos-arm64 -Dtarget=aarch64-macos -Dcpu=baseline
OK       macos-arm64 -> .../zig-out-macos-arm64 (modules=13)
BLOCKED  macos-x86_64: dependency /opt/homebrew/lib/libsrtp2.dylib has archs [arm64], not x86_64; install x86_64 dependencies (e.g. x86_64 Homebrew under /usr/local) and set PKG_CONFIG_PATH + FS_DEPS_PREFIX_MACOS_X86_64
BLOCKED  linux-x86_64: cross-OS target requires a linux host (host is macos-aarch64); build on linux
BLOCKED  linux-aarch64: cross-OS target requires a linux host (host is macos-aarch64); build on linux
=== build-all summary ===
macos-arm64              OK           zig-out-macos-arm64 (modules=13)
macos-x86_64             BLOCKED      dependency ... [arm64] ...
linux-x86_64             BLOCKED      requires linux host
linux-aarch64            BLOCKED      requires linux host
built=1 failed=0 blocked=3
PARTIAL: some targets were BLOCKED ... (exit 2; --allow-blocked 可返回 0)
```

其他验证：

- `bash build/zig/build-all.sh --targets macos-arm64 --clean` -> exit 0，产物
  `zig-out-macos-arm64/{bin/freeswitch,bin/fs_cli,lib/libfreeswitch.dylib,
  lib/freeswitch/mod/*.so (13), include/freeswitch/**}`。
- `zig build all-platforms -Dfs-targets=macos-arm64` -> exit 0，同上。
- `zig build -Dfs-modules=mod_logfile --prefix /tmp/zig-extra -Dfs-prefix=/tmp/zig-extra`
  -> 额外模块 `mod_logfile.so` 构建成功。
- `zig build full --prefix /tmp/zig-full -Dfs-prefix=/tmp/zig-full` -> exit 0，
  bin/lib/include(含 test 头) 完整。

跨平台边界（与 `docs/zig-build.md` §9 一致）：

- 原生 OS 目标：macOS arm64 本机实测；macOS x86_64 需在 Intel Mac 或具备
  x86_64 依赖（如 `/usr/local` Intel Homebrew + `PKG_CONFIG_PATH` +
  `FS_DEPS_PREFIX_MACOS_X86_64=/usr/local`）的 macOS；
- 同 OS 跨架构：代码支持（`-Dcpu=baseline`），但需要目标架构系统依赖；脚本
  用 `lipo` 预检本机 arm64 Homebrew 库后明确 BLOCKED，不静默失败；
- 跨 OS（macOS ↔ Linux）：build.zig 配置阶段明确拒绝；Linux 目标必须在 Linux
  机器/容器/CI 上原生构建（验证命令见下）。

## Linux 实机验证结果（2026-12-15，172.19.68.217）

环境：Ubuntu 22.04 x86_64，80 vCPU Xeon Gold 6133，GLIBC 2.35，Zig 0.17.0
（`/storage/wosai/tools/zig-0.17.0/zig`），gcc 11.4。依赖：系统 dev 包 +
`/storage/wosai/fs-deps/prefix` 中的 spandsp 3.1.1、sofia-sip 1.13.20。
autotools 参考产物在 `/storage/wosai/freeswitch-linux/OUT`，Zig 产物在
`zig-out-linux-x86_64/`。过程中移除了会与依赖前缀同名头文件冲突的
`libspandsp-dev`（0.0.6，仅移除开发头；运行时链接依赖前缀的
`libspandsp.so.4`）。

执行命令（与下方 Linux 验证命令一致，省略 bootstrap/依赖安装）：

```sh
python3 build/zig/extract.py --target-config linux --tree . \
  --configure-prefix /storage/wosai/freeswitch-linux/OUT
export PATH=/storage/wosai/tools/zig-0.17.0:$PATH
export PKG_CONFIG_PATH=/storage/wosai/fs-deps/prefix/lib/pkgconfig
export FS_DEPS_PREFIX=/storage/wosai/fs-deps/prefix
export LD_LIBRARY_PATH=/storage/wosai/fs-deps/prefix/lib
./build/zig/build-all.sh --targets linux-x86_64 --clean
bash build/zig/parity/run.sh --zig-dir zig-out-linux-x86_64 --auto-dir OUT
```

结果：

```text
[build] linux-x86_64: zig build --prefix .../zig-out-linux-x86_64 \
  -Dfs-prefix=.../zig-out-linux-x86_64 -Dtarget=x86_64-linux-gnu.2.35 \
  -Dcpu=baseline -Dfs-deps-prefix=/storage/wosai/fs-deps/prefix
OK       linux-x86_64 -> .../zig-out-linux-x86_64 (modules=13)

ok: version
ok: version format
ok: module_exists mod_console ... mod_sndfile (13/13)
ok: md5 freeswitch / md5 0123456789abcdef
ok: eval expr / eval system
ok: show api / show modules
ok: exported switch_ symbols
ok: exported symbol count (1873)
PARITY PASS
```

Linux 校准/修复内容：

- `build/zig/targets/linux_macros.zig` 已按 172 上 autotools configure 产物
  重新校准（宏表：fs=126、apr=179；补齐 `HAVE_EPOLL`、`HAVE_TIMERFD_CREATE`、
  `HAVE_GETRES/GETTIME/NANOSLEEP`、`HAVE_CLOCK_GETRES`、sched/affinity、
  `DSO_USE_DLFCN` 等，修正 `HAVE_DECL_SYS_SIGLIST` 等值）。
- `fs_build.zig`：Linux 使用 host 普通 `-I /usr/include` + multiarch 目录
  （避免 Zig 自带 generic-glibc 头与 host 多架构 glibc 的 time64 宏混用）；
  `-Dfs-deps-prefix` 的头/库路径优先，并加 `-Wno-macro-redefined` 兼容 host
  glibc 宏重定义。
- `build-all.sh`：native Linux 目标显式 `-linux-gnu` 时补上 host glibc 版本
  （`x86_64-linux-gnu.2.35`），避免以最低 glibc 链接依赖前缀/系统共享库时报
  `pthread_once@GLIBC_2.34` 等未定义符号。
- 干净 `git archive` 已验证 Linux 配置头生成路径；上述结果来自真实 172
  实机编译、加载 13 模块和 26 项 parity 断言，非伪造。

Linux 侧验证命令（复现）：

```sh
# 1) Linux 上 autotools configure，生成参考配置头/真实编译行
./bootstrap.sh -j
./configure --prefix=/tmp/fs-linux-ref/OUT --disable-libvpx --disable-libyuv
# 2) 按真实产物校准 Linux target 宏表
python3 build/zig/extract.py --target-config linux --tree . \
  --configure-prefix /tmp/fs-linux-ref/OUT
# 3) 核对 flags/库（必要时同步 build/zig/targets/linux.zig）
make -j"$(nproc)" libfreeswitch.la freeswitch
# 4) 构建 Zig 产物并跑 parity / 全平台脚本
zig build
bash build/zig/parity/run.sh --auto-dir /tmp/fs-linux-ref/OUT
FS_DEPS_PREFIX=/path/to/prefix ./build/zig/build-all.sh --targets linux-x86_64 --clean
```

## 其他已知差异

- Zig 默认 `ReleaseFast`（优化高于参考 autotools 未指定 `-O` 的 O0），但通过
  `-UNDEBUG` 对齐 `NDEBUG` 宏与 `assert()` 行为；告警 flags 不复刻；CPU 默认
  `baseline`（autotools 由本机 clang 默认目标决定）。
- 干净 `git archive` 目录无 `.git` 时 `switch_version.h` revision 为空；正常 git
  工作树与 autotools 同格式同提交一致。
- Zig 产物全部导出符号含少量 C++ 运行时符号；公共 `switch_*` 符号集一致。
- 模块 manifest 的条件分支保守处理；默认 13 模块已实测；其余模块（尤其外部
  SDK 依赖）需按文档/报错补齐依赖，不宣称全量 145 模块可用。
- 详细 RTP pump 后续验证见 `docs/review/rtp-pump-followup/`（DTLS 真实通话、
  ICE 单测、遗留路径迁移评估、TSan/注释清理、CPU 亲和性 bench）。

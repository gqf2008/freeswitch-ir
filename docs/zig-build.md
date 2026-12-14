# FreeSWITCH Zig 构建迁移设计说明

状态：**macOS arm64 已构建并通过 parity 测试**；新增「一条命令全平台构建」入口
（`build/zig/build-all.sh` / `zig build all-platforms`）已实现，macOS arm64 产物
实测通过；macOS x86_64 受本机 arm64 依赖库限制，Linux x86_64/aarch64 **待 Linux
机器验证**（本机容器环境未能启动，详见 `docs/zig-build-parity.md`）。
实现与证据见 `build.zig`、`build/zig/`、`docs/zig-build-parity.md`。

范围：在 FreeSWITCH 仓库内新增 Zig 构建入口，**不修改、不替换现有 autotools**；
autotools 仍保留为回退与 parity 对照基线。

## 1. 目标与非目标

目标：

- 在仓库根目录提供 `build.zig` / `build.zig.zon`，用 `zig build` 可构建
  `libfreeswitch`、`freeswitch` 主程序、`fs_cli` 与常用模块。
- 编译用的 C/C++ 编译器统一走 Zig（`zig cc` 前端），但编译宏、include、库依赖、
  特性开关按 target 查表，来源是 autotools 生成 Makefile 的真实编译行/链接行。
- 生成的配置头不依赖仓库里已经 `./configure` 过的脏状态；首次 clone 后可直接
  `zig build`（前提是系统依赖已安装）。
- macOS 为第一个完整验证平台；Linux 使用同一套 target 表（当前为初版，**待
  Linux 机器验证**：需在 Linux 上 configure 后用 `extract.py --target-config
  linux` 校准宏表与 flag/库清单并跑 parity 脚本）。
- **一条命令构建全平台产物**：`build/zig/build-all.sh` 按目标分目录输出
  `zig-out-<os>-<arch>/`（`macos-arm64`/`macos-x86_64`/`linux-x86_64`/
  `linux-aarch64`），每个目录含 `bin/{freeswitch,fs_cli}`、
  `lib/libfreeswitch.dylib|so`、`lib/freeswitch/mod/*.so`、`include/freeswitch/`；
  `zig build all-platforms` 委托同一脚本（见 §9）。

非目标：

- 不改现有 `configure.ac` / `Makefile.am` / `bootstrap.sh`。
- 不迁移 Windows/MSVC 构建（继续使用现有工程文件；Windows/IOCP 维持搁置）。
- 不承诺全量 145 个模块：默认提供并实测 13 个常用模块；`-Dfs-modules=` 可在
  默认集上叠加 manifest 中的模块，但未默认实测模块（尤其依赖外部 SDK 的模块）
  可能因缺依赖/条件分支失败，必须显式报错，不能静默跳过。详见 §3.2。
- 不改变 FreeSWITCH 运行时行为；`rtp-pump-*` 等配置保持原样。

## 2. 目录与文件

```
build.zig                     # Zig 构建入口（根目录）
build.zig.zon                 # Zig 包描述（无网络依赖）
build/zig/
  fs_build.zig                # fspr / core / freeswitch / fs_cli / modules 构建配方
  config.zig                  # 配置头渲染 + 公共 toolchain 选项
  config/switch_private.h.in  # autoheader 模板副本（不依赖已 configure 的树）
  config/fspr_private.h.in    # APR 私有头模板副本（保留 ../fspr_private_common.h，
                              #   由生成 shadow 树解析）
  targets/macos.zig           # macOS target 表（宏/include/系统库）
  targets/macos_macros.zig    # macOS 配置头宏表（extract.py 生成，勿手改）
  targets/linux.zig           # Linux target 表（同上，待 Linux 机器验证）
  targets/linux_macros.zig    # Linux 配置头宏表（初版，待 Linux 机器验证）
  sources.zig                 # 核心/APR/ESL 源与公共头清单（机器提取，勿手改）
  modules.zig                 # 模块清单（机器提取，勿手改）
  extract.py                  # 从 Makefile.am / 真实配置产物重新生成清单与宏表
  build-all.sh                # 一条命令构建全平台产物（按 target 分目录）
  parity/                     # Zig vs autotools 最小行为一致性测试
    run.sh                    # 启动两边实例并比较确定性命令输出
    minimal_conf/             # 最小 conf（加载默认模块，端口/密码由脚本生成）
docs/zig-build.md             # 本文档
docs/zig-build-parity.md      # parity 与全平台验收证据
```

生成物（均不提交）：`zig-out/`、`zig-out-<os>-<arch>/`、`.zig-cache/`。

## 3. 源码清单与模块清单来源

### 3.1 核心源码（`build/zig/sources.zig`）

`build/zig/extract.py` 从仓库内 **源码级 Makefile.am** 解析，不读取本机生成的
绝对路径 Makefile：

- `libfreeswitch_la_SOURCES`（`Makefile.am`，含 `src/switch_rtp_pump.c`、
  `libs/libteletone/src/*.c` 等；`ENABLE_CPP` 默认纳入 `src/switch_cpp.cpp`）。
- `libs/apr` 的 APR 源清单固定为 `libs/apr/build-outputs.mk` 中 unix 平台对象
  对应的 `.c`（生成到 `sources.zig`）。
- `fs_cli` 源清单来自 `libs/esl/Makefile.am`（`fs_cli.c` + `esl*.c` + `cJSON*.c`）。
- `public_headers` / `public_test_headers` 来自 `library_include_HEADERS` /
  `library_includetest_HEADERS`，安装到 `include/freeswitch/` 与
  `include/freeswitch/test/`。
- `apr_headers`：`libs/apr/include` 下全部 `.h` 清单（排除生成的 `fspr.h` 与
  `arch/unix/fspr_private.h`），构建时复制进生成 shadow 树（见 §5）。
- 路径统一规范化为仓库根相对路径，拒绝 `..` 逃逸；`mod_hash` 这类从模块目录
  反向引用 `../../../../libs/esl/src/*.c` 的路径归一为 `libs/esl/src/esl.c`。
- 参考 configure 关闭了 libyuv/libvpx（与当前 `OUT` 配置一致）；`libyuv_sources`
  清单仍保留在 `sources.zig` 中供未来 target 启用，但当前构建不编译 VPX/YUV。

重新生成：`python3 build/zig/extract.py --sources`。清单变更随 Makefile.am
修改一起提交；`extract.py` 在 CI/本地均可重复运行（幂等、原子写入）。

### 3.2 模块清单（`build/zig/modules.zig`）

模块清单一律从源码树枚举：遍历 `src/mod/<category>/mod_*`，解析各自
`Makefile.am`（不依赖已 configure 的模块 Makefile）：

- 源文件：`<mod>_la_SOURCES`，兼容 `+=` 与续行；wrapper 模式（如
  `mod_sndfile` 的 `libsndfilemod_la_SOURCES`）并入同名模块；路径按“模块目录
  相对存在优先、仓库根相对其次”解析（修复 `mod_v8` `src/*.cpp` 等）。
- 模块专属编译项：`<mod>_la_CFLAGS` 中除去 `$(AM_CFLAGS)` 公共项后的内容，
  例如 `-I.`、`-I$(ESL_DIR)/src/include`、`-DOPENAL_POSITIONING`；`$(VAR)`
  用 `Makefile.am` 中的定义展开，未解析的 `$(...)`/`${...}` token 直接丢弃
  （避免 `mod_lua` 产生字面量库名），路径类变量归一为仓库相对路径。
- 外部库：`<mod>_la_LIBADD` / `<mod>_la_LDFLAGS` 中的 `-l<name>` 与
  `$(XXX_LIBS)` 变量（仅当 `pkg-config --exists` 成功时解析可选包，避免
  `mod_sofia` 凭空带上未安装的 `stirshaken`），去掉核心已链接库。
- 条件块：解析器按保守策略处理 `if COND`（只对默认集所需的
  `HAVE_SNDFILE`/`ENABLE_CPP` 置真，其余默认假）。因此部分依赖外部 SDK 的
  模块会显示 `files=0`，在 `-Dfs-modules=` 选择时明确报错；默认 13 个常用
  模块源清单已逐一核对。

默认模块集（13 个常用模块，与旧工具链 `fs_selected_modules.txt` 对齐）：
`mod_console`、`mod_commands`、`mod_event_socket`、`mod_dptools`、
`mod_dialplan_xml`、`mod_loopback`、`mod_hash`、`mod_expr`、
`mod_conference`、`mod_fifo`、`mod_local_stream`、`mod_tone_stream`、
`mod_sndfile`。

- `-Dfs-modules=a,b`：在默认集上叠加（不允许未知模块；零源清单模块报错并提示）。
- `-Dfs-modules-list=true`：打印全部枚举模块、分类、源数量和模块额外依赖后退出
  （不触发编译/安装）。

重新生成：`python3 build/zig/extract.py --modules`。

## 4. 编译 flag / 宏：按 target 查表

每个 target 一个 Zig 常量表（`build/zig/targets/<os>.zig`），字段与真实
`make V=1` 编译行/链接行一一对应，并由 `extract.py --target-config <os> --tree
<已 configure 的树>` 从真实产物核对：

| 字段 | 内容 | 对应真实编译行 |
| --- | --- | --- |
| `public_defines` | `-DMACOSX`/`-D_GNU_SOURCE`、`-DHAVE_OPENSSL`、`-DCJSON_NESTING_LIMIT=64`、`-ffast-math` 等 | `SWITCH_AM_CFLAGS` |
| `core_defines` | `SWITCH_HAVE_PNG`、`SWITCH_HAVE_FREETYPE` 等特性宏 | `libfreeswitch_la_CFLAGS` / `CORE_CFLAGS` |
| `cxx_defines` | C++ 专用宏（Linux 含 `-fvisibility=hidden` + `SWITCH_API_VISIBILITY` 等） | `SWITCH_AM_CXXFLAGS` |
| `core_includes` | `src/include`、`libs/libteletone/src`；APR 头来自生成 shadow 树 | `SWITCH_AM_CPPFLAGS` |
| `apr_defines` | `-DDARWIN -DSIGPROCMASK_SETS_THREAD_MASK`（Linux: `-DLINUX -D_REENTRANT -D_GNU_SOURCE`） | `apr-1-config --cflags` / `apr_rules.mk` |
| `pkg_libs` / `system_libs` | 核心链接的系统库表 | `libfreeswitch_la_LIBADD` + `CORE_LIBS` |
| `fs_config` / `apr_config` / `apr_header_map` | 配置头宏定义表（见 §5） | 已 configure 的配置头 |

约定：

- 告警类 flag（`-Wall`、`-pedantic`、`-Werror`、`-Wno-...`、`-Wdeclaration-after-statement`）
  不进入 target 表——它们不改变目标码语义，且不同 clang 版本会因老代码告警中断。
  语义 flag `-std=c99`、`-ffast-math`、所有 `-D` 宏、所有 `-I`/`-L`/`-l` 语义保留。
- Zig `.fast` 会自动定义 `NDEBUG`；为与 autotools 宏集一致，所有 C/C++/APR/ESL
  编译显式追加 `-UNDEBUG`（保留 `assert()` 行为）。
- 优化级别差异（已知并刻意保留）：默认 Zig `ReleaseFast`（`-Ofast`/`-O2` 级
  优化）高于本机参考 autotools 的未指定 `-O`（O0）；旧工具链同样使用
  `ReleaseFast` 避开 Debug C 安全检查触发的旧代码 UB。需要逐指令对齐时显式
  `-Doptimize=Debug`/对照 autotools `CFLAGS`，见 §7。
- 默认 CPU 模型为 `baseline`（不依赖构建机 CPU 代际）；需要本机调优可传
  `-Dcpu=native`。`build-all.sh` 固定传 `-Dcpu=baseline` 保证可移植。
- 核心与模块分开生成编译参数：核心保留 `CORE_CFLAGS` 特性宏与 APR 头；模块
  只拿模块公共宏 + 模块专属项；C++ 源使用 `cxx_defines` 且不传 `-std=c99`，
  C++ 模块自动 `link_libcpp`。
- 系统依赖 include/lib 不硬编码 `/opt/homebrew/Cellar/<版本>`：通过
  `pkg-config`（Zig `linkSystemLibrary(..., .{ .use_pkg_config = .yes })`）获取；
  跨架构时可用 `-Dfs-deps-prefix` 覆盖 `/opt/homebrew` 路径（配合
  `PKG_CONFIG_PATH`）。
- 只支持 64-bit 小端、`aarch64`/`x86_64`、原生 target OS（host OS == target OS）。
  macOS 上指定 Linux 或反之在配置阶段明确报错退出；不支持 32-bit/大端/其它架构。

## 5. 配置头如何生成

Zig 构建不读取仓库中可能残留的 autotools 生成物，而是在 configure 阶段把
配置头和 APR 头 shadow 树渲染到 Zig 的 generated include 目录（`addWriteFiles`）：

1. **`switch_private.h`**
   输入 `build/zig/config/switch_private.h.in`（`autoheader` 输出的固定副本；
   `configure.ac` 变动时用 `autoheader` 刷新后同步）+ target 的 `fs_config` 宏表
   （`HAVE_*`、`SWITCH_*_DIR`、`PACKAGE_*`、`SIZEOF_*` 等）。模板顶格的
   `#undef NAME` 与 `# undef NAME`（autoconf extension macros 形式）若在宏表中
   则替换为 `#define NAME <value>`，否则写为 `/* # undef NAME */`；条件块原样保留。
   `SWITCH_*_DIR` 由 `-Dfs-prefix`（默认 `<repo>/zig-out`）派生；prefix 中的
   `"`/`\`/控制字符按 C 字符串转义或拒绝（换行/CR/NUL 直接报错），防止头注入。
2. **`switch_am_config.h`**
   输入 `src/include/switch_am_config.h.in`，按 target 位宽/平台/类型表替换
   `@short_value@`、`@long_value@`、`@voidp_size@`、`@prefix@`、
   `@ssize_t_fmt@` 等占位符，镜像 `configure.ac` 1136–1235 的选择：
   macOS LP64 使用 `long long` + `"%ld/%lu/%lld/%llu"`（size_t 用 `lu`）；
   Linux LP64 使用 `long` + `ld/lu`（size_t 也按 configure.ac 映射为 `ld`）；
   32 位逻辑保留但目标校验当前拒绝。
3. **`switch_version.h`**
   输入 `src/include/switch_version.h.template`，替换 `@SWITCH_VERSION_*@`
   （`major/minor/micro` 从 `configure.ac` 的 `AC_SUBST` 解析）；revision 按
   `build/print_git_revision.c` 的格式在 configure 阶段调用 `git` 计算
   （`+git~<UTC>~<short10>` 与 `git <short7> <UTC>`；负时间戳按 0 保护）。
   git 不可用时 revision 为空。
4. **APR shadow include 树（`apr_include/`）**
   构建时把 `libs/apr/include` 下全部头（清单来自 `sources.zig:apr_headers`）
   复制到生成目录 `apr_include/` 并保持相对路径；同时在该树内生成：
   - `apr_include/fspr.h`：输入仓库内 `libs/apr/include/fspr.h.in`，按 target 的
     `apr_header_map` 替换 120 个 `@placeholder@`，未解析占位符直接报错；
   - `apr_include/arch/unix/fspr_private.h`：输入
     `build/zig/config/fspr_private.h.in` + target 的 `apr_config` 宏表（同样
     处理 `# undef` 形式）；保留 `#include "../fspr_private_common.h"`，由 shadow
     树内复制的 `arch/fspr_private_common.h` 解析。
   核心/APR 的 include 搜索顺序只使用 `gen_dir`、`gen_dir/apr_include`、
   `gen_dir/apr_include/arch/unix` 优先；这样即使工作树里残留旧的
   `libs/apr/include/fspr.h` 或 `libs/apr/include/arch/unix/fspr_private.h`，
   头文件内的 quoted include（如 `fspr_arch_*.h -> "fspr_private.h"`）也会解析到
   生成 shadow 头，不会串用 autotools 产物。
5. **`esl_config_auto.h`**
   仅 `fs_cli` 需要：按 target 是否探测到 libedit 生成 `HAVE_LIBEDIT 1`（macOS
   SDK 存在 libedit 时同时输出 `HAVE_DECL_EL_PROMPT_ESC`/`EL_REFRESH`/
   `HAVE_EL_WSET`，与参考 `esl_config_auto.h` 一致）；探测不到时退化为无行编辑
   （`-x` 仍可用）。

修复点：所有生成配置头位于同一 generated include 目录；渲染为模板+target表+
prefix+git 版本的纯函数，同一提交/target 下可复现。`extract.py --target-config`
可从真实 configure 产物重建 `*_macros.zig`（模板副本漂移时同步刷新）。

## 6. 安装布局（zig-out）

默认安装前缀为 `<repo>/zig-out`（`--prefix` 可改安装位置；使用 `--prefix` 时请
同时传 `-Dfs-prefix=<同路径>` 让生成配置头的默认目录一致；`build-all.sh` 自动
同步两者）：

```
zig-out/
  bin/freeswitch          # 主程序（链接 libfreeswitch）
  bin/fs_cli              # ESL 命令行客户端（不链接核心）
  lib/libfreeswitch.dylib # macOS；Linux 为 libfreeswitch.so
  lib/freeswitch/mod/mod_*.so
  include/freeswitch/*.h  # 公共头（library_include_HEADERS）
  include/freeswitch/test/{switch_fct.h,switch_test.h}
```

- 模块文件名统一 `mod_<name>.so`（macOS 也使用 `.so` 后缀，与 FS
  `SWITCH_MOD_EXT`/旧工具链的 `mod/*.so` 约定一致）。
- 链接模型：可执行文件/模块通过 `-L<core 输出目录> -lfreeswitch` +
  `@executable_path/../lib`（Linux `$ORIGIN/../lib`）/模块
  `@loader_path/../../`（Linux `$ORIGIN/../..`）解析核心库；**不使用**
  `addLibrary` 的自动 rpath 生成，因此产物不包含 `.zig-cache` LC_RPATH，不需要
  安装后 `install_name_tool`/`patchelf`/重新签名。验证见
  `docs/zig-build-parity.md`。
- `libfreeswitch` 导出 `SWITCH_DECLARE` 符号；模块允许未解析符号并在运行时由
  核心解析（`linker_allow_shlib_undefined = true`）。Linux 未设置带版本号的
  soname（当前仅 `libfreeswitch.so`）。
- 运行时目录默认值由 `switch_private.h` 的 `SWITCH_*_DIR` 指向前缀；也可用
  `-base/-conf/-mod/-log/-db/-run` 覆盖。配置目录不自动复制：运行时可传
  `-conf conf/vanilla`（或自行复制到 `zig-out/etc/freeswitch`）。

## 7. 与 autotools 的 parity 验证方法

同一提交、同一台机器上分别：

1. `./bootstrap.sh && ./configure --prefix=$PWD/OUT ... && make -j && make install`
2. `zig build`（默认 `ReleaseFast`、baseline CPU）

`build/zig/parity/run.sh` 做最小可复现行为对比：

- 用同一份最小 `conf`（`build/zig/parity/minimal_conf/`，加载 13 个默认模块；
  event_socket 端口由脚本动态选取空闲端口，密码随机生成，避免与本地其它实例
  冲突/误操作；失败时保留临时目录与日志，成功时清理）。
- 启动 autotools 版与 Zig 版 `freeswitch -nf -nonat`，通过各自的 `fs_cli`
  执行确定性命令并比较（带期望值断言，避免 `false==false`/空输出假通过）：
  - `version`（两边完全一致且格式匹配）、13 个 `module_exists` 均为 `true`；
  - `md5` 两例（并校验已知摘要）、`eval ${expr(...)}`（期望 `7`）、
    `eval ${system(...)}`（期望 `parity`）；
  - `show api`（原始排序输出一致且含 `status`）、`show modules`（归一化去掉
    模块绝对路径一致）；
  - 导出 `switch_*` 符号集完全一致且数量 >=1000（当前 1902）。
- 脚本要求两边全部断言通过并输出 `PARITY PASS`；任一失败退出非 0，并输出
  两边 stdout 尾部与保留的完整日志目录。结果记录到 `docs/zig-build-parity.md`。
- 额外验证：`git archive HEAD` 干净树只拷贝新增构建文件执行 `zig build` 成功
  （树内无任何 autotools 生成头，验证 §5 的配置头生成/APR shadow 树独立性）。
- 当前状态：macOS arm64 已通过；Linux 侧 parity 脚本与 target 表已就绪，但
  **待 Linux 机器验证**（本地容器环境未能启动，未伪造 Linux 结果）。

## 8. 回退与风险

- autotools 完全不改：`bootstrap.sh`/`configure`/`make` 流程保持原样；Zig 只是
  新增入口。任何 Zig 构建问题可直接回退到 autotools 产物。
- 风险点：
  - 系统依赖版本/`.pc` 路径差异 → 用 pkg-config 解析并在 target 表中记录
    参考依赖；缺失依赖在 configure/构建早期报明确错误。
  - 配置头宏表漂移（`configure.ac` 变化）→ `extract.py --target-config` 可从
    真实 configure 产物重建宏表；模板副本需用 autoheader 刷新。
  - Linux target 表未经实机验证，且默认模块之外的 manifest 条件分支保守处理；
    详见 `docs/zig-build-parity.md` 与 `docs/review/zig-build/`。
  - 优化级别与 autotools O0 不同（刻意保留 ReleaseFast）；NDEBUG 已通过
    `-UNDEBUG` 对齐。

## 9. 一条命令构建全平台（本轮验收项）

入口：

```sh
./build/zig/build-all.sh --clean                 # 默认矩阵全部目标
zig build all-platforms                          # 委托同一脚本（可选 -Dfs-targets=...）
```

默认目标矩阵与输出目录（`zig-out-<os>-<arch>/`）：

| 目标名 | Zig triple | 输出目录 | 动态库 |
| --- | --- | --- | --- |
| `macos-arm64` | `aarch64-macos` | `zig-out-macos-arm64/` | `lib/libfreeswitch.dylib` |
| `macos-x86_64` | `x86_64-macos` | `zig-out-macos-x86_64/` | `lib/libfreeswitch.dylib` |
| `linux-x86_64` | `x86_64-linux-gnu` | `zig-out-linux-x86_64/` | `lib/libfreeswitch.so` |
| `linux-aarch64` | `aarch64-linux-gnu` | `zig-out-linux-aarch64/` | `lib/libfreeswitch.so` |

每个目录产物：`bin/freeswitch`、`bin/fs_cli`、`lib/libfreeswitch.{dylib,so}`、
`lib/freeswitch/mod/*.so`、`include/freeswitch/`（脚本构建后会校验这些文件并
打印 OK/FAIL/BLOCKED 汇总）。

跨平台能力边界（脚本按此预检并给出原因，不静默跳过）：

| 场景 | 支持情况 | 说明/验证命令 |
| --- | --- | --- |
| macOS arm64（Apple Silicon 原生） | 已实测 | `./build/zig/build-all.sh --targets macos-arm64 --clean` |
| macOS x86_64（Intel 原生） | 支持，待本机型验证 | 在 Intel Mac 上同上 `--targets macos-x86_64` |
| macOS arm64 ↔ x86_64 交叉 | 代码支持，需目标架构依赖 | 本机 Homebrew 为 arm64，脚本用 `lipo` 预检发现后标 BLOCKED；安装 x86_64 依赖（如 `/usr/local` Intel Homebrew）并设置 `PKG_CONFIG_PATH=/usr/local/lib/pkgconfig`、`FS_DEPS_PREFIX_MACOS_X86_64=/usr/local` 后重跑 |
| Linux x86_64 / aarch64 原生 | 支持，**待 Linux 机器验证** | 在对应 Linux 机器/容器/CI：`./build/zig/build-all.sh --targets linux-x86_64 --clean`（x86_64）或 `--targets linux-aarch64 --clean`（aarch64） |
| Linux 同 OS 跨架构 | 代码支持，需目标架构多架构/dev 包 | 安装对应架构 dev 包并配置交叉 `PKG_CONFIG_PATH` 后 `--targets <目标>` |
| macOS ↔ Linux 跨 OS | **不支持**（配置阶段显式报错） | 当前无 Linux sysroot/cross-pkg-config 支持；必须分别在 macOS / Linux 主机执行，见 `docs/zig-build-parity.md` 的 Linux 验证命令 |

精确的手动单目标命令（与脚本一致，供 CI 使用）：

```sh
zig build --prefix "$PWD/zig-out-macos-arm64" -Dfs-prefix="$PWD/zig-out-macos-arm64" \
  -Dtarget=aarch64-macos -Dcpu=baseline
zig build --prefix "$PWD/zig-out-linux-x86_64" -Dfs-prefix="$PWD/zig-out-linux-x86_64" \
  -Dtarget=x86_64-linux-gnu -Dcpu=baseline
# 交叉架构（示例 x86_64 macOS，需 /usr/local 下 x86_64 依赖）
PKG_CONFIG_PATH=/usr/local/lib/pkgconfig zig build \
  --prefix "$PWD/zig-out-macos-x86_64" -Dfs-prefix="$PWD/zig-out-macos-x86_64" \
  -Dtarget=x86_64-macos -Dcpu=baseline -Dfs-deps-prefix=/usr/local
```

限制与说明：

- 本机（macOS arm64）实测：`--targets macos-arm64 --clean` 成功生成
  `zig-out-macos-arm64/`（13 模块）；默认全矩阵输出中 `macos-arm64=OK`、
  `macos-x86_64=BLOCKED`（本机依赖库仅 arm64）、`linux-* = BLOCKED`
  （需 Linux host），脚本返回非 0 并明确打印原因（`--allow-blocked` 可在
  best-effort 场景返回 0）。Linux 侧尚未实机验证，未伪造通过结果。
- `build-all.sh` 使用 `-Dcpu=baseline` 避免把构建机 CPU 特性带入交叉产物；
  `--clean` 只删除脚本命名规则下的 `zig-out-<os>-<arch>` 目录。
- 验收检查项与独立评审/QA 记录见 `docs/review/zig-build/CHECKLIST.md`。

## 10. 评审与 QA 验收检查项

本轮验收必须覆盖：

1. 现有 autotools 构建未被修改、仍可回退；`zig build` 默认 macOS 全量构建 +
   干净树构建通过。
2. flag/宏与真实 Makefile 编译行一致（含 `-UNDEBUG`、C++ flags、Linux 可见性
   宏、target 特定 `switch_am_config.h` 格式/类型）；生成配置头与参考
   configure 宏集一致。
3. 模块清单/默认 13 模块、`-Dfs-modules` 叠加、`-Dfs-modules-list=true` 行为
   符合文档；未知/零源模块显式报错。
4. parity 脚本：随机端口/密码、期望值断言、失败保留日志、导出符号一致；
   `docs/zig-build-parity.md` 记录实测输出。
5. **一条命令全平台**：`build/zig/build-all.sh` / `zig build all-platforms`
   按 `zig-out-<os>-<arch>/` 输出 `bin/`、`lib/`（平台后缀）、`mod/`；跨 OS 与
   交叉架构的 BLOCKED/依赖边界明确，Linux 验证命令齐全；本机可验证目标
   （macOS arm64）实测通过。
6. Linux target 表明确标注「待 Linux 机器验证」，不伪造 Linux 结果。
7. 独立多角色评审（功能/性能/架构/鲁棒性/内存安全/安全/C 语言专项）报告
   齐全、高优先级问题修复、独立 QA 复验通过。

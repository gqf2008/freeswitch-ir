# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

FreeSWITCH: a modular softswitch / VoIP media server written in C. The core is a shared library (`libfreeswitch`), and nearly all functionality (endpoints, dialplans, applications, codecs, file formats, scripting) lives in runtime-loadable modules under `src/mod/`. Behavior is driven by XML configuration in `conf/`. Upstream docs: https://developer.signalwire.com/freeswitch/FreeSWITCH-Explained/ (README.md points there).

## Building

Autotools-based. Requires autoconf, automake, libtool, pkg-config, a C/C++ toolchain, and external deps (sofia-sip, OpenSSL, SQLite, spandsp, libks2, signalwire-c, ...). The macOS dependency set used by CI:

    brew install autoconf automake curl ffmpeg@7 gnu-sed jpeg ldns libpq@18 \
      libsndfile libtool lua opus ossp-uuid pcre2 pkgconf sofia-sip speex speexdsp \
      sqlite yasm
    brew install --adopt signalwire/homebrew-signalwire/libks2 \
      signalwire/homebrew-signalwire/signalwire-c2 signalwire/homebrew-signalwire/spandsp

Typical cycle:

    ./bootstrap.sh -j                  # generate ./configure, modules.conf, bootstrap libs
    ./configure --prefix=$PWD/OUT      # default prefix: /usr/local/freeswitch
    make -j$(sysctl -n hw.ncpu)        # Linux: -j$(nproc)
    make install
    make sounds-install moh-install    # prompts/MOH packages; needed for a usable install

Useful partial targets: `make core` (libfreeswitch only), `make modules`, `make install_mod`, `make -C src/mod/<category>/<mod>` (one module), `make print_tests` (lists every test in the tree), `make dox`.

Notable configure options: `--enable-address-sanitizer --enable-fake-dlclose` (the CI unit-test build), `--enable-optimization`, `--disable-libvpx` / `--disable-libyuv` / `--disable-srtp`, `--with-python3`, `--with-java=PFX`. Run `./configure --help`.

### Two module lists (do not confuse them)

- `modules.conf` (repo root, generated from `build/modules.conf.in` by `./bootstrap.sh`) selects which modules are **built**. Comment/uncomment entries, then re-run `./configure && make`. Entries may be `path|git-url` for out-of-tree modules.
- `conf/vanilla/autoload_configs/modules.conf.xml` selects which modules are **loaded at runtime** by an installed instance.

After editing `configure.ac` or any `Makefile.am`, re-run `./bootstrap.sh`. Build outputs that must not be committed: `configure`, `aclocal.m4`, `Makefile.in`, `config.log`/`config.status`, `src/mod/modules.inc`, `src/include/switch_version.h`, `*.o`, `.libs/`, and the libtool wrapper scripts in the repo root (`freeswitch`, `fs_cli`, ...).

## Running

After `make install`:

    $PREFIX/bin/freeswitch -nf -nonat    # foreground; -ncwait to daemonize
    $PREFIX/bin/fs_cli                   # console, requires mod_event_socket
    $PREFIX/bin/fs_cli -x "status"

With an explicit `--prefix` (FHS disabled), the layout is `$PREFIX/conf`, `$PREFIX/mod`, `$PREFIX/log`, `$PREFIX/db`. With the default prefix, FHS paths apply (`/etc/freeswitch`, `/usr/lib/freeswitch/mod`, `/var/log/freeswitch`). Override per run with `-base`, `-conf`, `-mod`, `-log`, `-run`, `-db`. Stock configs: `conf/vanilla` (full default), `conf/minimal`, `conf/testing`, `conf/sbc`, `conf/softphone`.

## Tests

Unit tests are shallow tests/benchmarks against `libfreeswitch`, written with `src/include/test/switch_test.h` (`FST_MINCORE_BEGIN("./conf")`, `FST_SUITE_BEGIN`, `FST_TEST_BEGIN`, `fst_check*`). Each suite has its own config next to it (`tests/unit/conf*`, a module's `test/` directory). Build (`make && make install`) before testing, and run from `tests/unit` so `./conf` resolves to the test config.

    make -s print_tests                                # all tests, including module tests
    cd tests/unit && ./run-tests.sh                    # all unit tests
    cd tests/unit && ./run-tests.sh 2 1                # chunk 1 of 2 (what CI does)
    cd tests/unit && ./test.sh tests/unit/switch_hash  # one test, with log/core-dump handling
    cd tests/unit && ./switch_hash                     # one test binary directly
    make -C src/mod/applications/mod_commands check    # a module's own tests
    make -C libs/esl check                             # ESL library tests

ASAN configuration used by CI: `./ci.sh -t unit-test -a configure|build|install -c freeswitch` (it enables `--enable-address-sanitizer --enable-fake-dlclose` and sets `ASAN_OPTIONS`). Static analysis: `./ci.sh -t scan-build -a ... -c freeswitch`. Test artifacts are `log_run-tests_*.html` and `backtrace_*.txt`; `collect-test-logs.sh` gathers them.

## Architecture

### Core library (`src/*.c`, headers in `src/include/switch*.h`)

- `src/switch.c` — `main()` and daemon lifecycle; calls `switch_core_init_and_modload()`.
- `switch_core.c` — global init, directory setup, core threads.
- Sessions and channels: `switch_core_session.c` (one session = one call leg, runs in its own thread), `switch_channel.c` (channel variables/state), `switch_core_state_machine.c` (dispatches state handlers).
- Channel states: `CS_NEW -> CS_INIT -> CS_ROUTING -> CS_EXECUTE -> CS_EXCHANGE_MEDIA` (or soft-execute/consume-media) `-> CS_HANGUP -> CS_REPORTING`; endpoints install `switch_state_handler_table_t` callbacks (on_init, on_routing, on_execute, on_hangup, ...).
- Media: `switch_core_media.c` (media handles, SDP, read/write), `switch_rtp.c`, `switch_core_codec.c`, `switch_jitterbuffer.c`, `switch_resample.c`, `switch_packetizer.c`. Applications tap the stream with media bugs (`switch_core_media_bug_add`) for recording, detection, ASR/TTS, etc.
- Call control / IVR: `switch_ivr*.c` (`switch_ivr_originate.c`, `switch_ivr_bridge.c`, `switch_ivr_play_say.c`, `switch_ivr_menu.c`, `switch_ivr_async.c`, ...).
- Events: `switch_event.c` — events are queued to a backend dispatch thread (APR FIFO) and delivered to bound callbacks; `mod_event_socket` exposes them over TCP.
- Config: `switch_xml.c` preprocesses `freeswitch.xml` (`X-PRE-PROCESS include`, `#include`, `#set`) into an XML tree; modules find config through `switch_xml_bind_search_function`.
- SQLite core DB (`switch_core_sqldb.c`, `switch_core_db.c`) tracks channels, registrations, limits, tasks; `switch_scheduler.c` runs scheduled tasks.
- C++/SWIG: `switch_cpp.cpp`, `src/include/switch_cpp.h`, `src/switch_swig.i`; Lua/Perl/Python/Java/.NET bindings are SWIG-generated (`build/swigall.sh`).

### Module system (`src/mod/<category>/mod_*`)

Every module is a shared object exporting `<name>_module_interface` via `SWITCH_MODULE_DEFINITION(name, load, shutdown, runtime)` (macro in `src/include/switch_types.h`). `load()` receives `switch_loadable_module_interface_t **module_interface` and registers implementations into its slots: endpoint, timer, dialplan, codec, application, chat application, api, json api, file, speech, asr, directory, chat, say, management, limit, database. Registration uses `SWITCH_ADD_API`, `SWITCH_ADD_APP`, `SWITCH_ADD_DIALPLAN`, `SWITCH_ADD_CODEC`, `SWITCH_ADD_CHAT`, `SWITCH_ADD_LIMIT`, or direct interface creation for endpoints (see `mod_sofia`). `switch_loadable_module.c` dlopens the modules named in the runtime `modules.conf.xml`.

Categories: `endpoints` (mod_sofia, mod_verto, mod_loopback), `applications` (mod_dptools, mod_commands, mod_conference, mod_voicemail, mod_fifo), `dialplans`, `codecs`, `formats`, `languages` (mod_lua, ...), `event_handlers`, `loggers`, `timers`, `say`, `asr_tts`, `databases`, `directories`, `xml_int`.

Bundled libraries are in `libs/` (APR, srtp, libvpx, libyuv, xmlrpc-c, libsndfile, libteletone, ...); `libs/esl` is the C event-socket client, which also builds `fs_cli`.

### Adding a module (repo checklist, from docs/SubmittingPatches)

- Add `<module>/Makefile.am`: include `$(top_srcdir)/build/modmake.rulesam`, set `MODNAME`, declare `mod_LTLIBRARIES`, link `$(switch_builddir)/libfreeswitch.la`.
- Add the module's `Makefile` to `AC_CONFIG_FILES` in `configure.ac`, plus any dependency checks/conditionals.
- Add a commented-out entry to `build/modules.conf.in`.
- Document the module in its header comment; use tabs, no trailing whitespace, keep non-exported symbols `static`. Per the patch guidelines, a new module should not add files to `conf/vanilla`.

### Runtime config model

`conf/vanilla/freeswitch.xml` is the root document. `#set` variables live in `vars.xml`; sections (`configuration`, `dialplan`, `directory`, `chatplan`, `languages`, `phrase`) `include` their subdirectories. Each module reads its own `<module>_conf.xml` under `autoload_configs/` through `switch_xml` bindings. `mod_dialplan_xml` and `conf/.../dialplan/*.xml` provide the default XML dialplan.

## Conventions

- C style: tabs for indentation (`.clang-format`: `UseTab: Always`, `TabWidth: 4`, `ColumnLimit: 120`, Linux brace style). Format with `clang-format`.
- Every source file carries the MPL 1.1 header and the Emacs/Vim modeline footer; keep them when creating files.
- Public API functions are wrapped in `SWITCH_DECLARE()`; module-internal symbols should be `static`.
- Commit messages (docs/SubmittingPatches): one logical change per commit, imperative present-tense subject under ~50 characters, body hard-wrapped at 68-72 characters, reference JIRA issues as `FS-XXXX #resolve`. Rebase instead of merging upstream.

## Gotchas

- The root `freeswitch`, `fs_cli`, `fs_encode`, `fs_tts`, `fs_ivrd` files are generated libtool wrappers/binaries from an in-tree build (gitignored); the real objects are in `.libs/`.
- Build-time `modules.conf` and runtime `modules.conf.xml` are independent; editing one does not affect the other.
- `make print_tests` and other make invocations in subdirectories run `config.status` and may regenerate Makefiles — this is normal, not a dirty-tree problem.
- `src/mod/modules.inc` and `src/include/switch_version.h` are generated from `modules.conf` / git; never edit them by hand.
- Unit tests are not end-to-end: they initialize the core directly with a local `conf/` and, for module suites, load the module from `../.libs/`.

# Stage 2 increment 1 UDP tport test record

> Historical record for increment 1 at commit `00ffdbf5b8`.  The current
> working tree adds the TCP increment to the same test source, so running the
> reproduction commands below now produces the UDP/TCP install log line and
> the counters recorded in `STAGE2-TCP-TEST-EVIDENCE.md`.

Date: 2026-12-15.  Branch: `feature/sip-io-uring-packet`.

## Repository test

`src/mod/endpoints/mod_sofia/test/test_io_uring_tport.c` is a standalone Linux
test (no FreeSWITCH core required).  `src/mod/endpoints/mod_sofia/Makefile.am`
registers the mode-runner script `test/test_io_uring_tport_modes.sh` in `TESTS`
under `if ISLINUX` and builds `test/test_io_uring_tport` with:

    -include $(srcdir)/test/io_uring_stub/switch.h

The preinclude defines FreeSWITCH's `SWITCH_H` guard and the logging stub, so
the real `src/include/switch.h` found via `AM_CFLAGS` is skipped and the shim's
only FreeSWITCH dependency (`switch_log_printf`) is stubbed.  The standalone
manual static builds below additionally pass `-Itest/io_uring_stub`.  The stub
header and mode script are unconditional `EXTRA_DIST` entries so release
tarballs built on macOS include them; the mode script is executable.

Expected host command on Linux with a configured tree (configure.ac requires
sofia-sip-ua >= 1.13.20; 1.13.17-1.13.19 standalone static builds use the
header/library pair directly):

    make -C src/mod/endpoints/mod_sofia check TESTS=test/test_io_uring_tport_modes.sh

Modes (each a separate process because su_port/vtable selection is
process-global; the script clears ambient `FS_SIP_IO_URING`,
`FS_SIP_IO_URING_PACKET` and `SU_PORT` before each mode):

    ./test_io_uring_tport                 # packet io_uring path
    TEST_EPOLL=1 ./test_io_uring_tport    # epoll su_port fallback
    TEST_DISABLED=1 ./test_io_uring_tport # FS_SIP_IO_URING_PACKET=off
    TEST_DEFAULT=1 ./test_io_uring_tport  # variable unset (default off)
    TEST_BADTOKEN=1 ./test_io_uring_tport # invalid token -> legacy/disabled
    TEST_SU_DISABLED=1 ./test_io_uring_tport # FS_SIP_IO_URING=off (unloadable)

`TEST_REQUIRE_URING=1` makes unavailable io_uring paths fail instead of
returning exit 77.  Without it, unavailable io_uring paths return 77, which
the script propagates as an Automake SKIP rather than PASS.

The test parses the stats output by exact whitespace/token boundaries (a
missing key returns error), checks fixed values and relations, and requires
all documented keys (including RX/TX errors, arm/submit errors,
`send_queue_full`, fallback reasons, every state/async counter, and
`can_unload()`):

- packet path: `enabled=1 installed=1`, positive RX/TX/poll-filtered/state/
  async counters, zero RX/TX/arm/submit errors, `send_queue_full=1`,
  all fallback counters zero, `states_created == states_destroyed`,
  `can_unload()==0`;
- epoll mode: `no_port > 0`, zero packet/state counters, all fixed zero
  counters checked, `can_unload()==0` (vtables installed);
- disabled/default/invalid modes: `enabled=0 installed=0`, `disabled=1`,
  zero packet/state/fallback counters, all async keys present,
  `can_unload()==0` (su_port preference installed);
- su_port-disabled mode: all packet/fallback counters zero,
  `can_unload()==1`.

Packet-path coverage in the test body: raw unconnected server receive with
source-address check; primary reply; FIFO two-datagram ordering; ~60 KiB
near-maximum datagram with tail-marker check; zero-length/runt discard
followed by a valid receive; malformed datagram followed by a valid receive;
genuinely connected UDP secondary creation (`TPTAG_CONNECT(1)`) with peer
send/receive and secondary `states_created` check; runtime dump enable after
tport creation via `tport_set_params(TPTAG_DUMP)` with dump-file content
check; `TPTAG_CLOSE_AFTER(1)` two-message ordering on a secondary with state
retirement after close, plus primary close-after sending two messages and
remaining open; send-queue-full rejection (`send_queue_full=1`); 64
tport churn with pending sends left across tport destroy and preserved/completed from the zombie path; pending-cancel
tport teardown; kernel-submitted recv teardown (`cancel_sqe` increment and
state retirement); cross-thread NOP submit through eventfd wakeup with
elapsed-time check; cross-thread `POLL_ADD` cancellation after kernel
submission (`cancel_sqe > 0`); su_port teardown with an in-flight
`RECVMSG` on a socketpair and completion before root destruction; and
su_port deinit with a live tport state (zombie detachment and state
retirement).

## Local Linux VM run

A local arm64 Ubuntu 24.04 VM (Linux 6.8) was used because the development
host is macOS.  sofia-sip 1.13.20 and 1.13.17 were cross-built from their
source tags into static aarch64 Linux (musl) libraries with `zig cc` (no
TLS/OpenSSL; the archive carries UBSAN instrumentation).  The standalone
binaries were linked statically with the shim sources and
`-DSIPU_TEST_STATIC_NO_TLS` (the weak TLS-reload stubs are excluded from
normal builds so they cannot interpose over a shared TLS-enabled library).

Latest packet-path run (sofia-sip 1.13.20, 2026-12-15):

    [log4] sofia: io_uring su_port installed
    [log4] sofia: packet io_uring UDP transport installed (sofia-sip 1.13.20)
    server bound 127.0.0.1:<ephemeral>
    packet_io: enabled=1 installed=1
    rx_packets=12 rx_bytes=63016 rx_errors=0
    tx_submitted=24 tx_completed=24 tx_bytes=28953 tx_errors=0
    arm_errors=0 submit_errors=0 send_queue_full=1
    fallback: disabled=0 version=0 sigcomp=0 no_port=0 dup=0 arm=0
    poll_filtered=91 states_created=91 states_destroyed=91
    su_port async: submitted=132 completed=132 cancelled=93 cancel_pending=82 cancel_sqe=11 pending=125 wakeups=82
    PASS tport io_uring smoke

Latest fallback/setup runs (same day):

    TEST_EPOLL=1:      PASS, no_port=89, zero states/packet counters,
                       async submitted=3 completed=3 cancelled=1 cancel_sqe=1
    TEST_DISABLED=1:   PASS, enabled=0 installed=0 disabled=1, zero states
    TEST_DEFAULT=1:    PASS, enabled=0 installed=0 disabled=1, zero states
    TEST_BADTOKEN=1:   PASS, enabled=0 installed=0 disabled=1, zero states
    TEST_SU_DISABLED=1: PASS, all packet/fallback counters zero, can_unload=1
    TEST_VERSION_MISMATCH=1 (20 headers + 17 archive binary): PASS,
                       enabled=0 installed=0 version=1 states_created=0

`test/test_io_uring_tport_modes.sh` ran all six modes in the VM with six
`PASS tport io_uring smoke` lines and exit 0.

The same normal suite was rebuilt and run against the 1.13.17 static library
with matching PASS counters.  An ASAN+UBSAN build
(`-fsanitize=address,undefined -fno-sanitize-recover=all`,
`ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1`)
reported no errors on the normal path suite; LeakSanitizer is unavailable in
the static musl VM binary, and TSAN was intentionally not attempted on the
static non-PIC sofia build.

Weak STUN linkage was checked by removing the STUN archive members from the
static library (`/tmp/libsofia-nostun.a`), relinking the test, and running the
normal suite in the VM: PASS with the same counters.  The shim only calls
`tport_recv_stun_dgram` when the weak symbol is nonnull.

Runtime/library capture-ABI skew was checked by linking a 1.13.20-header test
against the 1.13.17 archive: installation fails closed with
`fallback version=1`, logs the header/runtime conflict, creates no managed
states, and enables no shim.  A 1.13.17-header/1.13.20-library combination is
likewise rejected by the weak `tport_reload_tls` probe.

Standalone test builds define `SIPU_TEST_STANDALONE` so the DSO-pin
requirement (which fails closed in loadable mod_sofia) is skipped for the
static test executable; the production `mod_sofia` build has no such define.
Host/build checks: macOS build of `libsofiamod.la` succeeded; both shim
sources and the test compile for Linux target (aarch64-linux-musl) against
real FreeSWITCH headers under `-std=gnu99 -pedantic -Wall -Wextra
-Wdeclaration-after-statement -Werror`; `git diff --check` reported no
whitespace errors.  A full Linux autotools shared/Zig build was not available
on this macOS host and remains an explicit gate.

## Reproduction commands (local static cross-builds)

Build variants with the same shim/test sources, adding both standalone macros
(`-DSIPU_TEST_STANDALONE -DSIPU_TEST_STATIC_NO_TLS`).  Typical commands used:

    # 1.13.20 normal
    zig cc -target aarch64-linux-musl -static -std=gnu11 -O1 -g -D_GNU_SOURCE \
      -DSIPU_TEST_STANDALONE -DSIPU_TEST_STATIC_NO_TLS -fsanitize=undefined \
      -include test/io_uring_stub/switch.h \
      -I/tmp/sofia-install/usr/local/include/sofia-sip-1.13 -Itest/io_uring_stub -I. \
      test/test_io_uring_tport.c sofia_io_uring_port.c sofia_io_uring_tport.c \
      /tmp/sofia-install/usr/local/lib/libsofia-sip-ua.a -lpthread -ldl -o sip_tport_test
    # 1.13.17: same with /tmp/sofia-install17 headers+archive
    # ASAN/UBSAN: add -fsanitize=address,undefined -fno-sanitize-recover=all
    # no-STUN: same against /tmp/libsofia-nostun.a (STUN objects removed)
    # mismatch: same as 1.13.20 headers but link /tmp/sofia-install17/.../libsofia-sip-ua.a,
    #           then run with TEST_VERSION_MISMATCH=1
    # each mode: env -u FS_SIP_IO_URING -u FS_SIP_IO_URING_PACKET -u SU_PORT \
    #           TEST_REQUIRE_URING=1 /tmp/sip_tport_test
    # epoll mode adds TEST_EPOLL=1; disabled TEST_DISABLED=1; default TEST_DEFAULT=1;
    # badtoken TEST_BADTOKEN=1; su_disabled TEST_SU_DISABLED=1

No test logs or binaries are committed.

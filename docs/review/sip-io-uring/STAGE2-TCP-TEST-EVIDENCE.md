# Stage 2 increment 2 TCP tport test record

Date: 2026-12-15.  Branch: `feature/sip-io-uring-packet` (working tree after
`00ffdbf5b8`).

The existing standalone test `src/mod/endpoints/mod_sofia/test/test_io_uring_tport.c`
now also exercises TCP through the same six modes and the same mode-runner
script.  No new build target or test binary format is needed.  Shim-specific
TCP backpressure/PONG ordering tests run in managed packet mode; basic TCP
connect/framing/keepalive tests run in every mode (including legacy fallback).

## Added TCP coverage

- TCP server bind (`tcp` primary/listen), TCP client wildcard primary,
  nonblocking connect/accept through the io_uring su_port, returned secondary
  check, exact `states_created` +2 delta for connected+accepted secondaries
  (and +1 for a raw accepted connection), request delivery, server reply and
  client reply receive.
- A 300 KiB SIP message over TCP (`Call-ID: tcp-call-big`, `TAILMARKER`) to
  exercise receive-side stream fragmentation (lower-bound length + tail
  checked; TX partial-send resubmission is covered by the backpressure/EOF
  tests below rather than assumed from this size).
- Raw TCP framing: first half of a SIP message is asserted to have been
  consumed as exactly one partial read chunk (`rx_bytes` delta == half,
  `rx_packets` delta == 1, no message delivered) before the second write
  completes it; two SIP messages in one write are parsed as two messages.
- Whitespace keepalive tests: two 2-byte CRLF reads reach the 4-byte
  `TPTAG_PONG2PING(1)` threshold and emit a raw CRLF PONG; a <=8-byte
  whitespace prefix plus partial message reassembles; a mixed >8-byte
  whitespace+message chunk accounts keepalive and triggers PONG while
  delivering the message; a `TPTAG_KEEPALIVE(80)/TPTAG_PINGPONG(200)` server
  with a peer answering pings survives >650 ms and accepts a final message
  (verifying `tp_ptime` reset on receive).
- Slow-reader ordering/backpressure: two 1.5 MiB replies queued while the peer
  does not read; peer sends CRLF keepalive during the pending send and then
  half-closes its write side; a new small reply submitted after FIN succeeds;
  peer reads exact concatenated bytes and verifies message tails, a PONG
  after the queued replies (not inside them), and the post-FIN reply before
  EOF.
- 140 small replies queued synchronously without root stepping to fill the
  128-message shim FIFO and exercise tport queue-on-POLLOUT/EAGAIN; all 140
  are delivered in order and a final message after drain succeeds (existing
  connection remains usable; `send_queue_full` increases).
- Byte-budget backpressure below the 128-message cap: a 3.0 MiB reply plus a
  1.4 MiB reply exceed the 4 MiB FIFO while the message count is still small;
  exactly one EAGAIN rejection is observed, a 200 ms peer-not-reading window
  produces no POLLOUT retry loop, both messages drain in exact byte order and
  a final message still succeeds.
- Oversized stream message (>4 MiB): the send returns fatal `EMSGSIZE` (one
  server error report, zero `send_queue_full`/`tx_submitted` changes, peer
  sees connection close) and a fresh connection still receives a request.
- Forced receive-arm failure (`SIPU_TEST_STANDALONE` fault hook): the accepted
  secondary falls back to synchronous shim receive (`arm_errors`/`fallback
  arm` increment), still receives a request, queues PONG after pending large
  replies while peer sends CRLF, defers FIN behind the FIFO, accepts a
  post-FIN reply, delivers exact FIFO order and closes afterward.
- FIN while tport `tp_queue` is non-empty: 119 padded replies (~69 fill the
  shim 4 MiB FIFO, the rest wait in tport's 64-entry queue) plus a post-FIN
  reply (120 messages total); peer half-closes and queues the post-FIN reply;
  all 120 messages drain in order before EOF.
- Simulated fd/port mismatch (`sipu_tport_on_port_register` with a different
  port): the detached state drains the accepted big+small FIFO on its owned
  duplicate fd and retires cleanly with no TX errors.
- Port-deinit zombie stream completion (`sipu_tport_on_port_deinit` while a
  send is queued): the peer receives only the already-submitted message; the
  remaining two FIFO messages are dropped and counted (`tx_errors` +2), never
  one-shot flushed, and the detached state retires when the port drains.
- EOF-generated reply ordering (async and forced `legacy_recv` runs): a peer
  sends a truncated SIP request and half-closes; the server receive callback
  synchronously sends a 400 reply using tport, the deferred `vtp_shutdown`
  wrapper keeps `io_fd` alive past `tport_close()`, and the peer receives the
  complete 400 response before observing EOF/close.
- Shutdown/queue interactions (5 cases): (0) `tp_queue` nonempty with empty shim
  FIFO + `tport_shutdown(1)`, and (1) the same + `tport_shutdown(2)`/close,
  both must shut down immediately (deferred flag == 0) and peer sees FIN/close
  promptly; (2) shim FIFO (69 x ~60 KiB to the 4 MiB cap) and `tp_queue` (5
  messages) both nonempty + `tport_shutdown(2)`, and (3) same + `tport_shutdown(1)`:
  exactly the 69 accepted FIFO messages arrive in order, queued tport messages
  are absent, then FIN/close arrives and deferred flag is cleared; (4)
  `tport_shutdown(0)` while a 300 KiB shim send is pending is applied
  immediately (deferred flag == 0) and the pending message still drains without
  a write-side FIN.
- Existing UDP tests remain in the same suite.

## Latest local Linux VM run

Static aarch64-linux-musl test builds with `zig cc` (sofia-sip 1.13.20/1.13.17
archives, no TLS), run in the local Ubuntu 24.04 arm64 VM (Linux 6.8).
Managed packet-path output (1.13.20, latest; `tx_errors=2`, `arm_errors=2`
and `fallback arm=3` are the deliberate fault-injection expectations, and
`tpac_error: 90 (Message too large)` is the oversize test):

    [log4] sofia: io_uring su_port installed
    [log4] sofia: packet io_uring UDP/TCP transport installed (sofia-sip 1.13.20)
    server bound 127.0.0.1:<ephemeral>
    tpac_error: 90 (Message too large)
    packet_io: enabled=1 installed=1
    rx_packets=46 rx_bytes=365689 rx_errors=0
    tx_submitted=461 tx_completed=448 tx_bytes=28776757 tx_errors=2
    arm_errors=2 submit_errors=0 send_queue_full=6
    fallback: disabled=0 version=0 sigcomp=0 no_port=0 dup=0 arm=3
    poll_filtered=110 states_created=112 states_destroyed=112
    su_port async: submitted=621 completed=621 cancelled=109 cancel_pending=82 cancel_sqe=27 pending=153 wakeups=107
    PASS tport io_uring smoke

Fallback/setup modes with TCP tests enabled (all PASS):

    TEST_EPOLL=1:       no_port=94, zero states/packet counters
    TEST_DISABLED=1:    enabled=0 installed=0 disabled=1, zero states
    TEST_DEFAULT=1:     enabled=0 installed=0 disabled=1, zero states
    TEST_BADTOKEN=1:    enabled=0 installed=0 disabled=1, zero states
    TEST_SU_DISABLED=1: all packet/fallback counters zero, can_unload=1

Also PASS with the fault-injection/fallback-drain, EOF-reply and shutdown-queue
additions: 1.13.17 static build (`tx_submitted=462 tx_completed=448
tx_bytes=28776757 tx_errors=2`, `arm_errors=2 arm=3`,
`states_created=112 states_destroyed=112`), ASAN+UBSAN build
(`ASAN_OPTIONS=detect_leaks=0:abort_on_error=1`,
`UBSAN_OPTIONS=halt_on_error=1`; LeakSanitizer unavailable in static musl),
no-STUN static archive build, version-mismatch probe (20 headers + 17 archive,
`enabled=0 installed=0 version=1`), strict Linux-target clang compile with
`-std=gnu99 -pedantic -Wall -Wextra -Wdeclaration-after-statement -Werror
-DSIPU_TEST_STANDALONE`, and host macOS `libsofiamod.la` build.

Build commands are the same as `STAGE2-TEST-EVIDENCE.md` reproduction
commands (static binaries add both `-DSIPU_TEST_STANDALONE` and
`-DSIPU_TEST_STATIC_NO_TLS`); run each mode with `TEST_REQUIRE_URING=1` and the
sanitized `env -u` variables described there.

No test logs or binaries are committed.

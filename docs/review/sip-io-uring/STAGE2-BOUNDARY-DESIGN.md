# Stage 2 packet-I/O increment 1: UDP tport boundary design

Status: implementation candidate revised after independent review
(2026-12-15).

## Scope and non-goals

This increment moves **UDP** SIP datagram receive and send off the per-packet
`recvfrom`/`sendmsg` syscall path and onto the existing per-su_port io_uring
ring.  TCP and TLS tports stay on the legacy path and are reported as such;
TLS BIO/OpenSSL integration is the next increment.  No NTA/NUA, SIP parser,
dialog, transaction, NAT or STUN wire logic is modified.  The feature is
opt-in with `FS_SIP_IO_URING_PACKET=on` until the differential and soak gates
in `README.md` are met.

## sofia-sip boundary (external libsofia-sip-ua 1.13.x)

We do not fork or patch the external library.  `sofia_io_uring_tport.c`
mirrors the internal ABI needed by the shim and registers replacement UDP
vtables at `mod_sofia` load time through the exported
`tport_register_type()` call:

- `tport_vtable_t`: same 21 fields / order as `libsofia-sip-ua/tport/tport_internal.h`
  in the 1.13.x series (checked against 1.13.17, 1.13.18, 1.13.19, 1.13.20).
- `tport_s`: only the stable prefix through `tp_rlogged` is read/written;
  `tp_rcaptured` was inserted after that field in 1.13.18, so later fields
  are deliberately not accessed.  `tp_master` is reached through the stable
  prefix, and the master tail (`mr_root`, dump/capture fields) is located
  using `sizeof(tport_t)` read at runtime from the built-in UDP vtable's
  `vtp_secondary_size`, avoiding a version-specific constant.
- The shim accepts only the reviewed `SOFIA_SIP_VERSION` range 1.13.17-1.13.20
  (the local 1.13.17 tree and the 1.13.20 target pin); unknown versions
  disable the shim instead of reading a possibly extended structure.  At
  install time a weak `tport_reload_tls` reference probes the runtime library:
  that symbol exists in 1.13.18+ and not in 1.13.17, so header/runtime capture
  ABI skew fails closed and capture timing uses the runtime capability rather
  than the header version.  Same-patch downstream ABI changes remain a
  documented residual risk guarded by the runtime vtable-size/vtable-name
  sanity checks.  The layout assumptions are reviewed whenever the sofia-sip
  dependency moves.
- The adapter object sizes (`vtp_pri_size`, `vtp_secondary_size`) are copied
  from the built-in vtable so library allocations stay ABI-correct.  Our
  state is allocated separately and keyed by tport pointer; no tail storage
  is appended to `tport_t`.

If an installation assumption does not hold (non-1.13 version, header/runtime
capability mismatch, unexpected tport vtable size, SigComp active on the
primary, non-io_uring su_port, or failed fd duplication), the tport is left
on or returned to the original vtable functions and the corresponding fallback
counter is incremented.  Runtime dump/capture stays supported on the managed
path: the shim calls the exported `tport_dump_iovec` when dump is enabled, and
preserves legacy capture timing (`tport_capt_msg` directly on 1.13.17, and via
`tport_deliver` on 1.13.18+, where sofia-sip moved capture).  If a compressor
becomes active after state creation and a compressed datagram arrives, the
state yields to legacy polling instead of passing a NULL compressor context.
If arming a new receive fails, that state sets `legacy_recv` and restores
poll-based receive without disabling async sends.  Partial vtable
registration keeps the "installed" state set so unload stays blocked.

Licensing: because the tport shim mirrors internal LGPL-2.1 sofia-sip layouts
and UDP sequencing, `sofia_io_uring_tport.c` carries an LGPL-2.1 notice and
the directory includes `COPYING.LGPL-2.1` and `COPYRIGHTS.sofia-sip`; the
other new integration files remain under FreeSWITCH's MPL 1.1 header.

## Buffer ownership and lifecycle

- `struct sipu_state` represents one tport/fd.  A global hash table protected
  by `g_lock` owns one reference; active callers and each in-flight op hold
  additional references.  A state is freed only after it is removed from the
  map (`zombie=1`), all references are dropped and `ops==0`.
- Receive uses one owned 64 KiB buffer per state (covered by the 65,535-byte
  maximum UDP datagram).  Only one RECVMSG is outstanding per state.  The
  msghdr/iovec/source-address storage stays inside the state until its CQE
  has run.  The completion either feeds `tport_recv_event()` (which calls
  the vtable receive function and then `tport_parse` on the same su_port
  thread) or reports the error.  A new receive is armed only after the
  previous CQE has been retired.
- Send copies the message iovecs into an owned buffer before `vtp_send`
  returns success to tport.  Per-tport sends are serialized through a bounded
  FIFO (128 messages / 1 MiB), submitted one at a time, and partial stream
  completions resubmit the tail.  Send buffers are freed only after their CQE
  has been retired.  Sends carrying `TP_AI_CLOSE`/`TP_AI_SHUTDOWN` are copied
  into the same FIFO and their shutdown/close is applied only after all
  earlier queued messages and that message have completed successfully,
  preserving close-after-send ordering; close/shutdown flags are accepted
  only on secondary tports and only applied after a successful send, cleared
  on failed/dropped sends, and never poison subsequent primary sends.  Before
  any error callback removes a completed send from the FIFO, so a reentrant
  `tpac_error`/tport destroy cannot flush or double-free that send object.
  Oversized datagrams fail synchronously with `EMSGSIZE`; a full send queue
  fails synchronously with `ENOBUFS`.  Accepted async sends can still be
  dropped if the tport is torn down before their completion; that
  asynchronous acceptance/teardown difference from synchronous `sendmsg` is a
  documented limitation pending soak/parity gates.
- Each managed state owns a close-on-exec duplicate (`io_fd`) of the tport
  socket and all RECVMSG/SENDMSG SQEs use that duplicate.  tport may close or
  deregister its own fd while a request is queued/submitted; the duplicate
  keeps the same socket description valid (shutdown still affects it and is
  reported through the completion) until the state is freed.  The cost is one
  extra fd per managed UDP tport; a failed `dup` falls back to the legacy
  vtable.  On tport deinit the map reference becomes a local reference while
  the state is marked zombie and removed from the lookup table: when no send
  is in flight, accepted queued sends are flushed synchronously; when a send
  is in flight, it is allowed to finish and its zombie completion flushes the
  remaining FIFO in order; an in-flight receive token is cancelled.  Deinit/
  zombie flushing never invokes stack/error callbacks or `tport_shutdown()`
  on the half-destroyed tport; it only uses the retained duplicate fd for
  close/shutdown ordering.  If a receive token is still in the port's pending queue, cancel
  marks it cancelled there and delivers `-ECANCELED` without ever submitting
  the fd-based SQE; otherwise `IORING_OP_ASYNC_CANCEL` is queued.  The
  CQE/`-ECANCELED` completion is still observed before the state, duplicate
  fd and buffers are freed.  No buffer is reused or freed while a CQE is
  outstanding.  Fallback follows the same accepted-send preservation rule:
  queued sends are flushed synchronously when no send is in flight (or by the
  in-flight send's zombie completion in FIFO order), close/shutdown flags are
  applied, and receive cancellation is issued.
- Public async submit/cancel entry points are admitted through a
  process-global live-port registry (`g_live_mu`/condition): callers must
  hold a su_port/root reference for the complete submit/cancel call (explicit
  API lease precondition; the registry is not a substitute for that lease),
  and a caller must find the exact port pointer in the live list before it
  may touch port state or increment `api_users`.  On su_port teardown the port is removed from the
  live list and `shutting_down` is set under that same mutex, then teardown
  waits until `api_users == 0`; a late caller compares pointer values against
  the list without dereferencing the freed handle and gets `ESHUTDOWN`/not
  io_uring.  Teardown then detaches all managed tport states (marking port
  zombies), completes pending requests with `-ESHUTDOWN`, queues cancellations
  for active async slots, and drains CQEs until inactive or a 2-second bound.
  If the bound expires, remaining kernel references are intentionally
  abandoned: callbacks may never run and callers must treat all SQE-referenced
  memory as permanently leaked rather than freed while the kernel could still
  reference it; the ring/eventfd/mutexes are then released.  The shim
  registers a su_port deinit hook for this detach/drain handoff.
- Process-global registration must outlive any `mod_sofia` load attempt:
  `switch_sofia_io_uring_port_install()` pins the module DSO with an extra
  `dlopen()` reference before calling `su_port_prefer()` or registering the
  UDP vtables, so a later load failure whose error path calls `dlclose()`
  cannot leave dangling libsofia-sip callbacks.  `mod_sofia_shutdown` also
  returns `SWITCH_STATUS_NOUNLOAD` whenever the io_uring su_port or
  replacement UDP vtables were ever installed.  Unload is allowed only when
  installation returned before `su_port_prefer()`/vtable registration (for
  example `FS_SIP_IO_URING=off`).

## su_port integration and threading

All SQEs and CQEs remain owned by the su_port thread.  Other threads submit
async work by copying an SQE into a mutex-protected pending list and writing
an internal eventfd; the eventfd is armed with `IORING_OP_POLL_ADD` on the same
ring, so a blocked `io_uring_enter(GETEVENTS)` wakes and drains the list.  The
su_port thread stamps each submitted SQE with a tagged `user_data`
(poll/async/wakeup/cancel) and an async-slot generation; stale or mismatched
completion tokens are discarded.  Callbacks always run on the su_port thread.
No cross-thread access to io_uring ring memory or tport state occurs; FreeSWITCH
NUA API calls are serialized onto the Sofia root task and the shim's state
operations follow that ownership.

While an async receive is armed, the su_port registration/eventmask hooks
strip `POLLIN` from the poll SQE for that fd.  `POLLERR`/`POLLHUP`/`POLLOUT`
and connection-in-progress polling remain, so existing error, connect and
upstream paths still run.  Eventmask transitions that remove `POLLIN` cancel
the outstanding receive; re-enabling it re-arms after the cancel retires.
Tport completions are delivered through the existing `tport_recv_event()`
pipeline, preserving packet order and calling `tport_parse` on the same thread.

## UDP semantic parity

The directed receive path mirrors `tport_recv_dgram()`:

- source address and length reported to tport (and canonicalized), with the
  original source copied into the message address;
- runt (<=1 byte) discard, receive byte/message accounting via
  `tport_recv_bytes` (shim RX counters count accepted datagrams after
  runt/drop filtering), `msg_recv_commit`, simulated `tpp_drop`, SigComp and
  STUN dispatch to the existing `tport_recv_comp_dgram`/`tport_recv_stun_dgram`
  helpers;
- receive buffer is fixed at 64 KiB, which is at least the maximum UDP
  payload, so no datagram accepted by the legacy path is truncated.

The directed send path mirrors `tport_send_dgram()`'s destination handling
(connected sockets use the peer address; unconnected sockets use the message
address with the same IPv4-in-IPv6 mapped conversion), clears a stale socket
error with `su_soerror()` before sending, checks the 65507/65527 UDP payload
limit, and uses SENDMSG with `MSG_NOSIGNAL`.  `EAGAIN`/`EINTR` completions
retry (bounded); socket errors are not retried.  TX byte counters are added
only on positive completed bytes; final CQE errors call
`tport_error_report()` with the destination context (or NULL for connected
secondaries), including unconnected primaries.  Because `vtp_send` returns
success at async enqueue time, tport's per-message sent logging/dump/capture
happens before the kernel completion; the later error report is authoritative.
Asynchronous sends cannot reproduce legacy `tport_tsend()` synchronous
`-1`/errno returns for local send failures; this semantic timing difference
is documented for the differential gate.

## Switch and observability

`FS_SIP_IO_URING_PACKET` accepts the existing strict 1/true/yes/on and
0/false/no/off tokens.  It defaults to off; enabling it requires the io_uring
su_port (`FS_SIP_IO_URING` not disabled).  `sofia io_uring_stats` prints
packet I/O counters: RX packets/bytes/errors, TX submitted/completed/bytes/
errors, arm/submit errors, send-queue-full events, filtered poll events,
state create/destroy counts, fallback reasons (disabled, version, SigComp,
non-io_uring port, duplicate fd, arm failure), and su_port async counters
(submitted/completed/cancelled, pending cancellations, cancel SQEs, pending
queue entries and eventfd wakeups).

## Verification status and remaining gates

Local macOS cannot execute Linux io_uring, so the implementation was tested in
a local Linux 6.8 arm64 VM against from-source sofia-sip 1.13.20 and 1.13.17
builds.  The standalone test is `test/test_io_uring_tport` (built on Linux by
the mod_sofia Makefile target with a stub `switch.h` and the shim sources):

- passed in the packet path: raw unconnected server receive with source
  address check, primary reply, FIFO two-datagram ordering, ~60 KiB near-maximum
  datagram with tail-marker check, zero-length/runt discard followed by
  successful receive, malformed datagram followed by valid receive, genuinely
  connected UDP secondary creation (`TPTAG_CONNECT(1)`) with peer send/receive
  and secondary state accounting, primary close-after two-message send staying
  open and reusable, runtime dump enable after tport creation
  (dump file content checked), `TPTAG_CLOSE_AFTER` two-message ordering on a
  secondary with state retirement after close, send-queue-full rejection
  (`send_queue_full=1`), churn of 64 tports including pending sends left
  across tport destroy and preserved/completed from the zombie path,
  pending-cancel tport teardown,
  kernel-submitted recv tport teardown (`cancel_sqe` increment and state
  retirement), and port teardown with an in-flight socketpair receive;
  `states_created == states_destroyed` plus zero arm/submit errors; strict
  tokenized stat parsing verifies all keys including error/send-queue counters;
- passed fallback/setup modes: epoll su_port (`no_port=89`, zero states),
  `FS_SIP_IO_URING_PACKET=off`, unset (default off), invalid token (legacy
  packet path, `disabled=1`), and `FS_SIP_IO_URING=off` (su_port disabled,
  all fallback counters zero, `can_unload()` true);
- passed cross-thread NOP submit through eventfd wakeup (elapsed-time check)
  and cross-thread `POLL_ADD` cancellation after kernel submission
  (`cancel_sqe > 0`);
- passed with weak STUN symbol unresolved (static archive with STUN objects
  removed, verifying the no-STUN build links and runs);
- verified a 1.13.20-header/1.13.17-library link fails closed on the runtime
  capture-feature probe (`version=1`, no managed states);
- passed under ASAN + UBSAN (no reports) for the normal path suite; leak
  detection is unavailable in the static musl VM binary, and TSAN was not run
  because the local from-source static sofia build is non-PIC;
- both shim sources and the test compile Linux-target (aarch64-linux-musl)
  with real FreeSWITCH headers under `-std=gnu99 -pedantic -Wall -Wextra
  -Wdeclaration-after-statement -Werror`; full Linux autotools shared/Zig
  build remains a gate because the local host is macOS.  The mode runner
  `test/test_io_uring_tport_modes.sh` is registered in `TESTS`.  See
  `STAGE2-TEST-EVIDENCE.md` for the local run record and reproduction notes.

Remaining gates before default-enable/merge of the packet path:

1. Full Linux autotools shared build of `mod_sofia` and `make check` for the
   packet test target, plus Linux Zig build verification (local checks used a
   static cross-build and strict object compiles against real headers);
2. FreeSWITCH profile differential tests vs legacy epoll (OPTIONS/REGISTER/
   INVITE/200/ACK/BYE, retransmissions/timers, NAT/source reporting,
   malformed/truncated packets) over UDP, TCP and TLS once the stream/TLS
   increment exists, with the same scenario matrix run under both ports;
3. lifecycle soak with profile start/stop, `su_clone_start()` clone-thread
   ports, concurrent socket close/send, late SigComp activation, ring-full and
   arm/cancel retry stress, accepted-send teardown semantics, and
   slow-reader/backpressure coverage;
4. TSAN (or equivalent race) run with a shared/PIC OpenSSL-enabled sofia-sip
   build, and IPv6/IPv4-mapped/STUN/SigComp/tpp_drop/HEP-capture/send-error
   parity cases;
5. syscall/transaction performance report and license/project sign-off;
6. independent expert review, then default-enable/benchmark decision.

TCP and TLS packet I/O remain the next Stage 2 increment and are not claimed
complete by this design.

# Stage 2 increment 2: TCP stream tport boundary design

Status: implementation candidate for independent review (2026-12-15).
Builds on increment 1 UDP (`STAGE2-BOUNDARY-DESIGN.md`, pushed as
`00ffdbf5b8`).

## Scope and non-goals

This increment moves **TCP** SIP stream socket reads and writes onto the same
per-su_port io_uring ring used by the UDP shim and Stage 1 su_port.  It reuses
the existing async submit/cancel, eventfd wake, token/generation, port
lifetime, send FIFO, fallback and stats infrastructure.

TLS remains on the legacy sofia-sip tport path in this increment; TLS BIO /
OpenSSL integration is a separate increment so TCP framing can be validated
first.  TLS isolation is currently verified by code inspection only: the TLS
vtables are not replaced and `tport_tls_init_secondary()` calls the library
`tport_tcp_init_secondary()` directly rather than the replaced vtable hook, so
no shim state is created for TLS tports (the local VM builds use
`--without-openssl`).  No NUA/nta/dialog/parser/SigComp policy logic changes.
The feature uses the same opt-in `FS_SIP_IO_URING_PACKET=on` switch as UDP.

## sofia-sip boundary and layout

`sofia_io_uring_tport.c` additionally mirrors and registers replacement
`tport_tcp_vtable` / `tport_tcp_client_vtable` through the exported
`tport_register_type()`:

- Primary TCP/listen initialization, accept wakeup and TLS vtables are left
  untouched.  Only TCP **secondary** connections (accepted or connected) get a
  managed `sipu_state(stream=1)`: `vtp_init_secondary`,
  `vtp_deinit_secondary`, `vtp_recv`, `vtp_send` and `vtp_secondary_timer` are
  wrapped.
- The existing version gate (1.13.17-1.13.20 compile range plus the weak
  `tport_reload_tls` runtime capture-ABI probe) is enforced before any UDP/TCP
  vtable is registered.
- Stream receive needs `tp_ping` (whitespace keepalive counter), which lies
  after `tp_rlogged`.  The shim computes its offset from the reviewed 1.13.17
  vs 1.13.18+ layout difference (`tp_rcaptured` insertion) using the runtime
  capture-feature probe; `tp_ptime` is in the stable prefix and is
  cleared on every accepted stream read as upstream does.  PING/PONG offset
  and keepalive behavior are exercised by the VM tests on both 1.13.17 and
  1.13.20 builds.
- The LGPL-2.1 notice and `COPYING.LGPL-2.1` / `COPYRIGHTS.sofia-sip` added for
  the derived UDP sequencing cover this file; no new external dependency is
  introduced.

## Buffer ownership and stream semantics

- A managed TCP secondary owns one close-on-exec duplicate fd (`io_fd`) and
  one 64 KiB receive buffer; one `IORING_OP_RECVMSG` is outstanding at a time.
  CQE data is fed into the tport stream parser through `tport_recv_iovec` +
  `msg_recv_commit`, preserving exact split/coalesced SIP framing and
  `tp_msg` fragmentation across multiple reads.  The receive buffer is never
  reused while a CQE can still write into it.
- EOF (`RECVMSG` returning 0) commits any partial message with `eos=1` and
  returns `again == 0` to `tport_recv_event` (which parses and shuts the
  secondary down).  If the shim send FIFO **or** tport's own `tp_queue` is
  nonempty when FIN arrives, EOF is deferred (`eof_pending`) until both drain,
  so upstream shutdown cannot discard accepted responses; new sends after a
  peer write-half-close remain accepted into the FIFO while EOF is pending
  (only actual tport close rejects sends).  Managed stream registrations strip `POLLHUP` from the poll mask so
  upstream `tport_hup_event()` cannot preempt this FIN/FIFO ordering; EOF and
  errors are delivered from the async `RECVMSG` CQE.  Nonblocking errors
  (`EAGAIN`/`EWOULDBLOCK`) retry arming; other errors report through the
  legacy tport error path.  If readiness/error callbacks arrive while an async
  receive is still pending, the shim returns `again == 1` without inventing an
  EOF.
- Leading whitespace keepalive handling mirrors `tport_recv_stream()`'s
  accounting: all-whitespace chunks update `tp_ping` without creating a SIP
  message; short (<=8 byte) whitespace prefixes are consumed before a
  following message; mixed larger chunks account the leading whitespace and
  keep the message; `ping` resets on positive data.  When the 4-byte PONG
  threshold is reached, a PONG obligation is recorded and a raw `CRLF` item is
  appended to the shim send FIFO behind any already accepted messages (if the
  FIFO is full or tport has queued messages, the obligation is deferred until
  the queue has room), so PONG never interrupts a partially sent SIP message.
  The periodic synchronous `tport_tcp_ping()` helper is deferred by the
  secondary-timer wrapper while shim sends or tport-queued messages are
  pending; when idle it remains a small direct keepalive write (documented
  residual sync path, not normal SIP traffic).  The same suffix layout is used
  by the synchronous fallback receive path (below), so PONGs still enter the
  shim FIFO.
- Stream receive dump/capture follows the same version timing as UDP: dump via
  `tport_dump_iovec`; direct `tport_capt_msg` on 1.13.17; capture delegated to
  `tport_deliver` on 1.13.18+.
- Send copies message iovecs into an owned buffer and returns total bytes to
  tport; per-tport FIFO ordering, one SENDMSG at a time, partial completion
  tail resubmission, payload/queue bounds, close/shutdown-after-send on
  secondary tports, zombie-completion accounting/close, and error reporting
  reuse the reviewed increment-1 machinery.  Stream messages are not subject to
  the UDP 65,507-byte datagram limit; the stream send queue cap is 4 MiB (128
  messages), versus 1 MiB for UDP.  Stream sockets do not call the UDP
  stale-error `su_soerror()` clearing (matching `tport_send_stream()`).
- Stream backpressure: when the shim FIFO is at its 128-message or 4 MiB byte
  cap, `vtp_send` sets `defer_pollout`, returns `-1` with `EAGAIN`, and tport
  treats that as blocking (queue in its own `tp_queue`/`POLLOUT` path) rather
  than fatal-closing (UDP keeps `ENOBUFS`).  Any stream capacity rejection
  sets the deferral flag even when the pending byte count is below 4 MiB (for
  example a 0.2 MiB message rejected behind 3.9 MiB), and the su_port eventmask
  hooks mask `POLLOUT` while the flag is set or the FIFO is full.  `POLLOUT` is
  restored only after the shim FIFO is completely empty, so a still-too-large
  queued message cannot busy-loop on the writable socket.  A single message
  larger than the 4 MiB cap can never fit; it returns `EMSGSIZE` (fatal, like
  an upstream MTU violation: error report + close) instead of `EAGAIN`, so
  tport never queues it and never spins.  The connection remains usable after
  ordinary backpressure drains.
- EOF-generated replies: a response sent synchronously from a receive callback
  during EOF parsing (for example a 400 Bad Request for an EOF-truncated
  request) is accepted into the shim FIFO, so `tport_has_queued()` is false
  when `tport_recv_event()` calls `tport_shutdown0(..., 2)`/`tport_close()`.
  The TCP vtable therefore installs a `vtp_shutdown` wrapper.  For `how > 0`
  (write half-close/close) with a managed stream that still owns shim FIFO
  sends (`send_inflight`/`send_head`), it records `shut_pending`/`shut_how`
  and skips the socket shutdown, keeping the connection alive through `io_fd`
  after tport closes its original descriptor; accepted sends finish draining
  (including across the secondary-zap/draining handoff), then the deferred
  shutdown is applied.  It never waits on tport's `tp_queue`: upstream drops
  `tp_queue` immediately after `vtp_shutdown` for `how` 1/2 and `tport_close`
  deregisters the tport, so waiting on it could strand the shutdown with no
  future shim completion.  `how == 0` (read-side shutdown) is always applied
  immediately and is never deferred behind outbound queues.  With an empty
  shim FIFO, `shutdown(tp_socket, how)` runs directly as upstream does.  This
  is tested with both async receive and forced `legacy_recv` fallback, plus
  shutdown/close with an empty shim FIFO and nonempty `tp_queue`, both queues
  nonempty, and `how == 0` while shim sends are pending.
- Destroy/fallback: on tport deinit with queued/in-flight stream sends, the
  state is kept alive in a draining list and the FIFO is drained asynchronously
  via the io_uring port (partial completions resubmit tails; final completion
  releases the drain reference).  Receive-arming failure for a stream keeps
  the send FIFO and receive framing under shim control: `legacy_recv` now
  selects a synchronous shim receive path on the owned duplicate fd (sharing
  the whitespace/PONG-FIFO/partial-message parser with the async path), rather
  than calling upstream `tport_recv_stream()`; deferred legacy EOF uses
  `tport_stall()` and resumes with `tport_continue()` after the FIFO and
  `tp_queue` drain.  A full fd/port mismatch detaches the state from the
  tport (so it cannot corrupt a new legacy socket) but does not free an
  in-flight SQE: the state moves to the same draining list and completes the
  accepted FIFO on the owned duplicate fd; `sipu_flush_queued_sends()` is
  UDP-only.  If the su_port is gone (zombie stream completion after port
  deinit) the remaining stream FIFO is dropped and accounted in `tx_errors`,
  never one-shot flushed.  UDP flush semantics are unchanged.  Deinit/zombie
  flush never invokes tport error/shutdown callbacks on a half-destroyed
  tport.  `POLLHUP` stays stripped for managed streams, and PONG scheduling is
  suppressed once the tport is closed/shutting down.

## Observability

The existing `sofia io_uring_stats` packet counters cover both protocols;
`rx_packets`/`rx_bytes` count accepted transport reads/datagrams (for TCP, the
accepted read chunks, not SIP message count), and TX counts async SENDMSG
submissions/completions (including queued raw PONG bytes).  Fallback counters
and `can_unload()` are unchanged.

## Verification status and remaining gates

Local Linux 6.8 arm64 VM static tests against sofia-sip 1.13.20 and 1.13.17
pass (details in `STAGE2-TCP-TEST-EVIDENCE.md`): TCP client/server connection,
accepted + connected secondary state-count assertions, request/reply, 300 KiB
and 1.5 MiB stream messages, split-write partial reassembly assertions,
coalesced two-message parse, whitespace keepalive/PONG threshold and timeout
tests, mixed whitespace+message, slow-reader backpressure/PONG ordering and
post-FIN half-close reply, 140-message count backpressure, byte-budget
backpressure without a POLLOUT loop, oversized-message EMSGSIZE recovery,
FIN while `tp_queue` is nonempty with a post-FIN reply, forced receive-arm
failure using the synchronous shim receive path (PONG/FIN ordering), fd/port
mismatch draining, port-deinit stream FIFO drop accounting, synchronous
EOF-generated reply after truncated request+FIN (async and forced legacy
receive), UDP regression
suite, six fallback modes, ASAN+UBSAN, no-STUN, version-mismatch probe, strict
Linux-target compile and host macOS build.

Remaining gates before default-enable/merge of TCP:
1. TLS packet-level io_uring increment (BIO/OpenSSL backpressure and TLS
   semantics; TLS legacy non-regression runtime test with OpenSSL);
2. full Linux shared autotools/Zig build and profile differential tests over
   TCP/TLS (connect failure, peer reset, mixed timing, large messages beyond
   queue cap);
3. lifecycle soak with clone-thread/TSAN, ring-full arm/cancel stress, and
   performance report;
4. independent expert review, then default-enable/benchmark decision.

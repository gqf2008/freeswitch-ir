# Stage 2: SIP signaling packet-level io_uring

Status: established 2026-12-15 after `affcb4be10`.
Increment 1 UDP packet io_uring implemented, independently reviewed and pushed
as `00ffdbf5b8` (see `STAGE2-BOUNDARY-DESIGN.md` / `STAGE2-TEST-EVIDENCE.md`).
Increment 2 TCP stream packet io_uring independently reviewed and pushed as
`0446a08ae3` (see `STAGE2-TCP-BOUNDARY-DESIGN.md` /
`STAGE2-TCP-TEST-EVIDENCE.md`).  Increment 3 TLS stream packet io_uring is an
implementation candidate (see `STAGE2-TLS-BOUNDARY-DESIGN.md` /
`STAGE2-TLS-TEST-EVIDENCE.md`) pending the remaining documented gates.

## Current baseline

FreeSWITCH `mod_sofia` now installs an optional io_uring based sofia-sip
`su_port` on Linux (`src/mod/endpoints/mod_sofia/sofia_io_uring_port.c`).
It replaces the su_root reactor's readiness notifications with
`IORING_OP_POLL_ADD` and its timeout wait with
`io_uring_enter(...IORING_ENTER_EXT_ARG)`.  With
`FS_SIP_IO_URING_PACKET=on` the registered UDP/TCP/TLS tport vtables also
move packet/socket `RECVMSG`/`SENDMSG` onto the same ring (for TLS, OpenSSL
record crypto remains in userspace with raw ciphertext record I/O on the
ring; `su_soerror`, STUN and SigComp remain on the original tport paths).

## Goal

Move SIP transport packet I/O itself onto io_uring for FreeSWITCH's
mod_sofia profiles while preserving NUA/transaction, NAT, TLS, and wire
behavior:

- UDP: io_uring RECV/RECVMSG into owned per-socket buffers, direct feed to
  `tport_recv_event`/`tport_parse` on completion; SEND/SENDMSG from owned
  transmit buffers.
- TCP/TLS: use io_uring for socket reads/writes into tport's stream/TLS
  buffers; TLS encryption/decryption remains in userspace OpenSSL (kernel
  zero-copy is not possible for TLS records).  Connect/accept may be moved
  to io_uring in a later step.
- Keep the existing epoll reactor as automatic fallback and keep a runtime
  switch to disable io_uring SIP I/O.
- No changes to SIP wire semantics, dialog/transaction logic, or RFC
  routing; no kernel-bypass dependency.

## Required design work before packet-level code

1. **sofia-sip patch/fork boundary**: tport recv/send is internal to
   external libsofia-sip-ua. Choose a minimal, reproducible patch/fork
   (pinned to 1.13.20) or an in-tree compatibility shim, with build and
   symbol checks in both autotools and Zig builds. Document ABI/version
   assumptions and licensing.
2. **Buffer ownership and lifecycle**:
   - per-fd recv buffer slot with generation/token identity;
   - never reuse/close a recv buffer until its CQE is retired or cancel
     completion is observed;
   - send buffers take a ref on `msg_t`/owned bytes until SEND completion;
   - handling of `EAGAIN`, short/partial TCP sends, send errors, socket
     close/cancel, shutdown, and queue backpressure;
   - no cross-thread buffer access; all ring SQEs/CQEs owned by the su_port
     thread, or explicit eventfd handoff with generation fencing.
3. **tport integration semantics**: preserve packet ordering, source address
   reporting for responses/NAT, STUN keepalive handling, stream framing
   partial reads, TLS bio read/write backpressure, and su_root readiness
   edge cases.
4. **Fallback and observability**: explicit config/env switch; stats for SQE
   submit/complete, tx drops/errors, buffer waits, fallback reason.

## Acceptance plan

- Differential SIP tests against legacy epoll port: OPTIONS, REGISTER,
  INVITE/200/ACK, re-INVITE, CANCEL, BYE, retransmissions/timers, over UDP,
  TCP and TLS, plus malformed/truncated packets and spoofed/invalid sources.
- Lifecycle tests: concurrent socket close/deregister while recv/send in
  flight; slow reader/backpressure; SEND completion after tport msg free;
  process shutdown drain; long churn/soak; ASAN/UBSAN/TSAN clean.
- Performance report separate from the RTP media 10x campaign: syscall
  counts, SIP transactions/sec, p50/p99 response latency, CPU per 1000
  OPTIONS/INVITEs, fallback verification.
- Independent expert review required before merge/push of packet-level
  changes, with findings recorded in this directory.

## Non-goals for this stage

- Rewriting NUA/nta transaction state machines or SIP parser.
- AF_XDP/kernel bypass for SIP.
- Kernel TLS offload; TLS crypto stays in userspace.
- Zero-copy for TLS payloads.

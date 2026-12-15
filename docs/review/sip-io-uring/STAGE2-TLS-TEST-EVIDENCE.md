# Stage 2 increment 3 TLS tport test record

Date: 2026-12-16.  Branch: `feature/sip-io-uring-packet` (working tree after
`69dabf8a0c`).  TLS packet-level io_uring is implemented as an uncommitted
candidate for independent review; no TLS code is merged/pushed yet.

## Implementation boundary exercised

- `sofia_io_uring_tport.c` adds a TLS vtable shim for TCP-over-TLS secondaries:
  legacy handshake remains on sofia-sip `tport_tls_connect`/`tls_connect`
  with the socket BIO; on first post-handshake send/recv/wakeup/set_events the
  state activates atomically (duplicate `io_fd`, 64 KiB raw recv buffer, two
  memory BIOs, `SSL_CTX_up_ref`, `SSL_set_bio`, `bio_con=NULL`) and moves raw
  TLS record I/O to the same per-su_port io_uring ring.
- OpenSSL symbols are resolved into a local function-pointer table from weak
  references plus `dlsym(RTLD_DEFAULT)`; TLS install is all-or-nothing and is
  skipped when libsofia-sip has no TLS or any OpenSSL/TLS symbol/vtable shape
  check is missing (no-TLS builds unchanged).
- Send: plaintext FIFO with 128-message/4 MiB budget plus per-chunk 512-byte
  TLS record-expansion reserve, 64 KiB OOB headroom and 512-byte close_notify
  reserve; `SSL_write` in <=16 KiB chunks into memory BIO, ciphertext drained
  into a separate raw SENDMSG FIFO with partial-completion tail resubmit;
  `TP_AI_CLOSE`/`TP_AI_SHUTDOWN` cleared and tracked; EAGAIN defers POLLOUT
  until outbound accounting empties; single plaintext message over effective
  cap returns fatal `EMSGSIZE`.
- Receive: async RECVMSG on `io_fd` -> rbio -> `SSL_read` into owned plaintext
  buffer (outside parser callbacks) -> `tport_recv_iovec`/`msg_recv_commit`
  stream parser with decrypted-plaintext dump/capture. Raw FIN is classified
  externally while keeping SSL usable for EOF-generated replies/close_notify;
  EOF is deferred until outbound queues/tp_queue drain.
- Ownership/shutdown: active deinit detaches `tlstp_context` before upstream
  deinit, shim frees via `SSL_free`/`SSL_CTX_free`/`su_home_unref` (never
  upstream `tport_tls_free`/`tls_free`); active shutdown `how>0` emits a
  verified close_notify, drains ciphertext, then applies `shutdown(io_fd,how)`;
  inactive/fallback paths forward original TLS vtable methods; active
  wrappers never call upstream `tport_tls_events/set_events/recv/send/shutdown`.
- Test hooks (`SIPU_TEST_STANDALONE`): forced pre-swap activation failure,
  forked-child/pthread off-thread abort guard, and deterministic one-shot
  injection into resolved `SSL_read`/`SSL_write`/`SSL_shutdown` result+error
  (`WANT_READ`, `WANT_WRITE`, fatal, partial-positive `SSL_write`), plus a
  test-only read-shut marker for the active connection to exercise the
  how0-equivalent no-input path deterministically.
- Review fixes applied: raw-FIN `SSL_read` WANT_READ EOF classification uses
  current `SSL_pending()==0` (partial trailing record included); abort state
  still drains produced ciphertext / fatal alert to a live port and applies
  shutdown without waiting on unsendable ciphertext/wbio; draining TLS states
  are torn down on port deinit and release when port-lost, with the
  port-deinit pump list scheduled after unlock; plaintext/EOF delivery
  revalidates `registered` and non-closed tport; `SU_WAIT_ERR` routes through
  `tport_error_event`; shutdown WANT retries are active and bounded; no raw
  receive rearm or processing after fatal abort; `SSL_write` WANT_WRITE
  retries bounded after wbio drain; activation pumps/drains `SSL_pending`;
  `SSL_read` WANT_READ retries a bounded number of times when buffered
  rbio/`SSL_pending` input exists; `SSL_write` WANT_READ retries once before
  arming raw receive and takes a bounded failure path when raw input cannot be
  consumed (raw FIN, EOF pending/committed, how0 read shutdown, zombie,
  port-lost, closed/unregistered/stalled tport); that bounded failure keeps
  already-produced ciphertext flushing and drops only blocked plaintext with
  `tx_errors`.

## Added TLS test (new file)

`src/mod/endpoints/mod_sofia/test/test_io_uring_tls.c` is registered under
`if ISLINUX` + nested `if HAVE_TLS` in `Makefile.am` (links
`$(SOFIA_SIP_LIBS)` and `$(openssl_LIBS)` and defines strong OpenSSL anchors
for static archive extraction).  It carries the full MPL header and modeline
footer.  The no-TLS `test_io_uring_tport` target remains unconditional on
TLS.  Coverage:

- TLS client/server handshake and SIP OPTIONS request/200 reply through tport
  TLS (`tls` transport, test-only embedded self-signed cert fixture written to
  a mkdtemp dir with `tptag_certificate` on `tport_tbind`).
- Multi-record 100 KiB plaintext in both directions (>16 KiB records,
  multiple TLS ciphertext sends, `TPTAG` message maxsize), tail content
  assertions and plaintext/raw byte counter deltas.
- TLS backpressure: 120 padded (~60 KiB) server replies queued without root
  stepping; outbound budget fills after ~66 messages, `send_queue_full`
  increments, tport queues on POLLOUT, and all 120 deliver in order after
  deferred POLLOUT restoration; `errors=0`.
- Graceful local `tport_shutdown(cli_sec, 1)`: client emits close_notify,
  server receives clean TLS EOF (close_notify_rx), sends reciprocal
  close_notify, no TLS errors, states retire (created==destroyed).
- EOF-truncated SIP request + raw TCP FIN without close_notify (raw OpenSSL
  client nonblocking handshake): server receives truncated message as error
  and synchronously sends 400 from the receive callback; the shim keeps SSL
  usable, encrypts/sends the 400, emits close_notify and closes; client
  receives the complete 400 then clean `SSL_ERROR_ZERO_RETURN` (not
  unexpected EOF); `close_notify_tx>=1`, errors=0.
- Forced pre-swap activation failure: one side falls back to original TLS
  socket-BIO methods, request/reply still succeeds, `fallback_activate`
  increments and errors stay unchanged.
- Oversize TLS plaintext (>4 MiB): synchronous `EMSGSIZE` fatal, error
  callback fires, no TLS counter error increment, connection closes.
- Deterministic fault injection on the normal TLS session: one-shot
  `SSL_read` WANT_WRITE and `SSL_write` WANT_WRITE do not fail or spin and
  increment `want_write=3`; one-shot `SSL_shutdown` WANT_WRITE on graceful
  `tport_shutdown` still exchanges close_notify cleanly; one-shot
  `SSL_read` WANT_READ and `SSL_write` WANT_READ on the large-message exchange
  retry and deliver (`want_read` +2).
- Fatal fault test (fresh TLS pairs): defensive positive partial `SSL_write`
  return takes the fatal EIO path (server error callback, no reply delivered);
  two forced `SSL_shutdown` WANT_READ results take the bounded failure path
  (client error reported, `want_read` +2, no peer `close_notify_rx`);
  read-shut active client with a 60 KiB first reply already queued followed by
  a forced `SSL_write` WANT_READ on the next reply: the first reply's produced
  ciphertext still flushes and is delivered (`KEEPCIPHER1`), the blocked second
  reply is dropped (`tls_errors` +1, `tx_errors` +1).
- Off-thread guard: forked child creates a pthread calling `tport_tsend` on
  the active secondary with test abort hook; child dies SIGABRT before shim/SSL
  state access.
- Stats checks (`tls: handshakes/active/ssl_*_calls/*_plain_bytes/
  raw_*_bytes/want_*/close_notify_*/fallback_*/errors/off_thread`), no-TLS
  build keeps TLS counters zero and passes unchanged.

## Local Linux VM results

Static aarch64-linux-musl builds with `zig cc` (no shared build host),
run in the local Ubuntu 24.04 arm64 VM (Linux 6.8).  Test env:
static OpenSSL 3.0.15 at `/tmp/openssl-install/{include,lib}`; TLS-enabled
sofia-sip 1.13.20 at `/tmp/sofia-tls-install` and 1.13.17 at
`/tmp/sofia-tls-install17` (both built with `--with-openssl`, static musl).
Link order:
`test_io_uring_tls.c sofia_io_uring_port.c sofia_io_uring_tport.c
libsofia-sip-ua.a libssl.a libcrypto.a -lpthread -ldl`.

sofia-sip 1.13.20 (latest run):

    [log4] sofia: io_uring su_port installed
    [log4] sofia: packet io_uring UDP/TCP transport installed (sofia-sip 1.13.20)
    [log4] sofia: packet io_uring TLS stream transport installed (sofia-sip 1.13.20)
    tpac_error(srv): 90 (Message too large)
    tpac_error(srv): 5 (I/O error)
    tpac_error(cli): 5 (I/O error)
    tpac_error(cli): 5 (I/O error)
    tpac_error(cli): 32 (Broken pipe)
    packet_io: enabled=1 installed=1
    rx_packets=520 rx_bytes=7501554 rx_errors=0
    tx_submitted=514 tx_completed=514 tx_bytes=7498619 tx_errors=2
    arm_errors=0 submit_errors=0 send_queue_full=1
    fallback: disabled=0 version=0 sigcomp=0 no_port=0 dup=0 arm=0
    poll_filtered=0 states_created=13 states_destroyed=13
    tls: handshakes=12 active=0 ssl_read_calls=527 ssl_write_calls=510
    tls: rx_plain_bytes=7487438 tx_plain_bytes=7487295 raw_rx_bytes=7501554 raw_tx_bytes=7498619
    tls: want_read=19 want_write=3 close_notify_tx=8 close_notify_rx=2
    tls: fallback_activate=1 fallback_missing=0 errors=3 off_thread=0
    su_port async: submitted=1044 completed=1044 cancelled=10 cancel_pending=0 cancel_sqe=10 pending=14 wakeups=12
    PASS tls io_uring smoke

Also PASS: TLS-enabled sofia-sip 1.13.17 build (same PASS); ASAN+UBSAN build
(`-fsanitize=address,undefined -fno-sanitize-recover=all`,
`ASAN_OPTIONS=detect_leaks=0:abort_on_error=1`,
`UBSAN_OPTIONS=halt_on_error=1`; LeakSanitizer unavailable in static musl);
existing no-TLS `test_io_uring_tport` packet suite still PASS with zero TLS
counters; strict Linux-target compile of `sofia_io_uring_tport.c` and
`test_io_uring_tls.c` with `-std=gnu99 -pedantic -Wall -Wextra
-Wdeclaration-after-statement -Werror`; `git diff --check` clean.

## Remaining gates / known gaps before merge

- Remaining deterministic fault-injection coverage still to add: fatal
  `SSL_shutdown` failure path, real `how==0` tport_shutdown plus
  post-close_notify `SSL_write` WANT_READ bounded failure (covered here with a
  read-shut marker), zombie-drain WANT_READ, complete-record +
  trailing-truncated-record + FIN classification test, TLS 1.2 explicit
  negotiation/renegotiation and TLS 1.3 KeyUpdate/NewSessionTicket OOB budget,
  port teardown/fd mismatch with live SSL and primary-destroyed-during-drain,
  and shutdown queue boundary combinations.
- Production Linux autotools static link compiles
  `sofia_io_uring_tls_anchor.c` (strong non-weak OpenSSL references, called
  from `sipu_tls_resolve_api()`) under nested `ISLINUX`/`HAVE_TLS` and adds
  `$(openssl_LIBS)`; `build/zig/modules.zig` is regenerated via
  `extract.py --modules` and now includes the anchor file,
  `-DSIPU_TLS_STATIC_ANCHORS`, and `ssl`/`crypto` in `mod_sofia` ext_libs
  (`extract.py` evaluates `ISLINUX`/`HAVE_TLS` defaults and expands
  `openssl_CFLAGS`/`openssl_LIBS`).  Regeneration drops the stale explicit
  `-Isrc/mod/endpoints/mod_rtmp` manifest flag, so
  `src/mod/endpoints/mod_rtmp/rtmp_video.c` now includes `"rtmp_video.h"`
  quote-style (source-local resolution); `zig build modules
  -Dfs-modules=mod_rtmp` produced `zig-out/lib/freeswitch/mod/mod_rtmp.so`.
  A full production-style static binary link/NULL-table probe and Zig
  mod_sofia build execution remain explicit gates (only the standalone TLS
  test link and mod_rtmp Zig probe are executed locally so far).
- Independent expert review of the code + tests is required before commit/push.

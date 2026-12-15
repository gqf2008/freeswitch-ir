# Stage 2 increment 3: TLS stream tport boundary design (proposal v3)

Status: local design proposal revised after three independent design reviews
(2026-12-16). Builds on increment 2 TCP (`0446a08ae3`). No TLS I/O code has
been written yet.

## Scope and non-goals

- Move post-handshake TLS application-data raw socket reads/writes onto the
  per-su_port io_uring ring. OpenSSL still performs all TLS record crypto and
  certificate verification in userspace.
- TLS handshake/connect/accept stays on the existing sofia-sip
  `tport_tls_accept`/`tport_tls_connect`/`tls_connect` socket-BIO path and
  `SSL_accept`/`SSL_connect`; moving connect/accept/handshake raw I/O to
  io_uring is an explicit later step.
- TLS 1.2/1.3 session behavior, ALPN, tickets, certificate checks and SIP wire
  semantics are unchanged. TLS 1.2 renegotiation is not newly enabled; tests
  verify library-default behavior (OpenSSL 3 default: disabled) and generic
  WANT-state pump handling. ALPN is passed through unchanged.
- No new build dependency for the default/no-TLS build: `sofia_io_uring_tport.c`
  includes no OpenSSL headers; TLS code uses opaque declarations, mirrored
  constants validated against real OpenSSL headers in the TLS test build, weak
  sofia/OpenSSL symbols plus `dlsym(RTLD_DEFAULT)` resolution, and installs
  only when all required symbols resolve and `sofia_sip_has_tls != NULL`.

## Symbols, ABI and static-link gates

1. TLS installation gate (all-or-nothing atomic probe before any vtable
   mutation):
   - `sofia_sip_has_tls != NULL`;
   - weak `tport_tls_vtable` / `tport_tls_client_vtable` present with
     `vtp_name == "tls"`, non-null `vtp_init_primary`, `vtp_deinit_primary`,
     `vtp_wakeup_pri`, `vtp_connect`, `vtp_init_secondary`,
     `vtp_deinit_secondary`, `vtp_shutdown`, `vtp_set_events`, `vtp_wakeup`,
     `vtp_recv`, `vtp_send`; expected null `vtp_deliver`, `vtp_prepare`,
     `vtp_keepalive`, `vtp_stun_response`, `vtp_next_secondary_timer`,
     `vtp_secondary_timer`;
     TLS `vtp_secondary_size == g_tport_size + 2*sizeof(void*)` for both
     vtables, where `g_tport_size` is the existing runtime capture-ABI
     `sizeof(tport_t)` (not TCP's equality check).
   - Exact OpenSSL function-pointer table (resolved once; any missing pointer
     disables TLS install with log + `tls_fallback_missing_symbols`):
     `BIO_s_mem`, `BIO_new`, `BIO_free`, `BIO_read`, `BIO_write`, `BIO_ctrl`,
     `SSL_set_bio`, `SSL_read`, `SSL_write`, `SSL_get_error`, `SSL_pending`,
     `SSL_shutdown`, `SSL_get_shutdown`, `SSL_is_init_finished`, `SSL_free`,
     `SSL_CTX_free`, `SSL_CTX_up_ref`, `ERR_clear_error`.
     Resolution tries weak symbol addresses and `dlsym(RTLD_DEFAULT, name)`.
     No direct weak calls exist; every call goes through the table.
     `BIO_set_mem_eof_return` / `BIO_ctrl_pending` use `BIO_ctrl` with
     constants mirrored from OpenSSL (`BIO_C_SET_BUF_MEM_EOF_RETURN`,
     `BIO_CTRL_PENDING`) and static-asserted in the TLS test translation unit
     that includes `<openssl/bio.h>/<openssl/ssl.h>`. `SSL_ERROR_*` and
     `SSL_RECEIVED_SHUTDOWN`/`SSL_SENT_SHUTDOWN` are mirrored and asserted
     the same way. Raw FIN is classified externally without invoking a fatal
     OpenSSL unexpected-EOF error, so no version-dependent reason-code
     extraction is required; `ERR_clear_error` clears expected WANT paths.
     Support claim: tested with OpenSSL 3.0.15; an OpenSSL 1.1.1 header probe
     (static asserts on 1.1.1-defined constants) is a required gate before
     claiming 1.1.x compatibility.
   - Static-link extraction: every TLS-enabled static link (test, `mod_sofia`
     static, Zig/musl static targets) must use the same shared link rule:
     libsofia archive first, then `libssl.a libcrypto.a`, and strong anchor
     references for every symbol in the table above:
     `BIO_s_mem BIO_new BIO_free BIO_read BIO_write BIO_ctrl SSL_set_bio
     SSL_read SSL_write SSL_get_error SSL_pending SSL_shutdown SSL_get_shutdown
     SSL_is_init_finished SSL_free SSL_CTX_free SSL_CTX_up_ref ERR_clear_error`.
     Anchors are implemented with `-Wl,-u,<sym>` (or a tiny anchor object with
     strong address references) in the common static TLS link rule, not only
     in the test target. A build gate links a production-style static target
     and fails if any table pointer resolves NULL in an otherwise TLS-enabled
     binary. No-TLS static links include no OpenSSL libraries, have all weak
     pointers NULL, skip TLS install and keep zero TLS counters. Shared builds
     resolve through `dlsym(RTLD_DEFAULT)` (OpenSSL loaded by libsofia) with
     the same all-or-nothing probe; hidden symbols just disable the TLS
     increment.
   - Existing weak test stubs (`tport_wss_create_ssl_ctx`, `SSL_CTX_free`,
     `tls_reload_cert`) stay in the no-TLS test target; the TLS test target
     omits duplicate stubs and links OpenSSL.
2. Layout mirroring:
   - Mirror only the stable `tls_t` prefix through `subjects` (home, ctx, con,
     bio_con, type/accept/verify bitfield word, read_events,
     read_buffer/read_buffer_len, write_events, write_buffer/write_buffer_len,
     subjects). The 1.13.20 tail (`version`, `timeout`, `verify_depth`) and
     the 1.13.17 `tls_free` vs 1.13.20 `tport_tls_free` rename are not
     touched: active shim cleanup never calls upstream free. Layout probes
     compiled against both 1.13.17 and 1.13.20 internal headers assert field
     offsets of this prefix.
   - `tport_tls_t` tail pointers are read at `(char*)self + g_tport_size`
     (`tlstp_context`) and `+ sizeof(void*)` (`tlstp_buffer`), never as a
     fixed struct.

## Vtable wrapper matrix, hooks and activation

- Wrapped slots: `vtp_init_secondary`, `vtp_deinit_secondary`, `vtp_shutdown`,
  `vtp_set_events`, `vtp_wakeup`, `vtp_recv`, `vtp_send`. Primary/listen slots
  and timer slots stay original; `vtp_secondary_timer` remains NULL and
  activation is never claimed from timers.
- State modes: `tls=1, tls_active=0` (legacy handshake), `tls_active=1`
  (shim memory BIO + raw io_uring), `tls_fallback=1` (pre-swap activation
  failure; all wrappers forward originals for that state).
  - Inactive/fallback: every wrapper forwards the saved original TLS method;
    all su_port hooks early-return/pass-through with no event filtering,
    cancellation or state mutation. Port-deinit may detach inactive state
    records but never touches tport/TLS and never invokes TCP fallback_state.
    Inactive/fallback `vtp_shutdown` forwards upstream; for `how>=2` upstream
    calls static deinit immediately, so the later wrapped deinit sees
    `tlstp_context == NULL`/`tlstp_buffer == NULL`; the wrapped deinit
    tolerates NULLs and only frees the shim state record.
  - Active: wrappers never call upstream `tport_tls_events/set_events`,
    `tls_want_*`, `tport_tls_recv/send/shutdown`; they use the shim pump and
    `io_fd` only. Active `vtp_set_events` is the shim replacement: it updates
    poll registration through `su_root_eventmask(root, tp_index, tp_socket,
    self->tp_events)` (events filtered by the active hook below) and requests
    raw receive arming or deferred POLLOUT; it never invokes `tls_events()`.
- Activation `sipu_tls_activate(st)` (called at top of active-capable wrappers
  except `vtp_deinit_secondary`, which never activates):
  - Requires `tp_is_connected && SSL_is_init_finished && !tp_closed`; if the
    tport is being destroyed without application I/O, deinit takes the legacy
    path and never activates.
  - Idempotent, su_port/Sofia-root-thread only, matching the existing tport
    contract. Implementation must audit FreeSWITCH/mod_sofia/NUA call sites
    (tport_tsend/tport_tqsend/tport_shutdown/tport_destroy from NUA callbacks,
    timers, shutdown paths) and record the audited list before merge; no
    vtable-level rejection is attempted because upstream tport_tsend mutates
    tport state before vtp_send and a non-blocking error would call
    tport_send_fatal/tport_close on the wrong thread (EAGAIN queues, positive
    lies). The wrapper records the creating su_port thread identity and, under
    `SIPU_TEST_STANDALONE`, an off-thread entry runs a test hook that aborts
    the child before touching SSL/state so a forked test can verify the guard
    fires without assuming tport remains untouched; production relies on the
    audited root-thread contract and increments a diagnostic
    `tls_off_thread_calls` counter only in the test/debug hook.
  - Atomic pre-swap: dup `io_fd`, allocate 64 KiB raw recv buffer, TLS queues,
    both memory BIOs (`BIO_s_mem`) and `SSL_CTX_up_ref(tls->ctx)` for the
    state's draining lifetime, then one `SSL_set_bio(ssl, rbio, wbio)`.
    Pre-swap failure cleans up everything acquired before `SSL_set_bio` and
    sets `tls_fallback=1` (full legacy fallback): close `io_fd`, free the
    memory BIOs/buffers, and if `SSL_CTX_up_ref` already ran, release it with
    `SSL_CTX_free(tls->ctx)` (original socket BIO/SSL untouched; no accounting
    residue). Post-swap failure is an error path (never falls back to socket
    BIO). After swap: `BIO_ctrl(rbio, BIO_C_SET_BUF_MEM_EOF_RETURN, -1, NULL)`,
    `tls->bio_con = NULL`, `tls->read_events=write_events=0`,
    `read_buffer_len=0`, `write_buffer=NULL`, `write_buffer_len=0`;
    rbio/wbio ownership transfers to SSL; `tls_get_socket()/tport_get_socket()`
    returns -1 while active.
  - Activation from the first post-handshake `vtp_wakeup`: before returning,
    the state arms raw RECVMSG (if tport events include IN), drains any
    `SSL_pending` plaintext via the pump (under `in_pump`), and calls
    `sipu_restore_poll(tp)` so the su_port hook atomically replaces the
    handshake mask (IN|ERR|HUP) with the active shim mask (mask IN while raw
    recv is in flight/stalled; strip HUP). If activation fails, set
    `tls_fallback=1` and forward the original TLS wakeup with the original
    events rather than dropping readiness.
- Per-mode su_port hook action matrix for active TLS:
  - `register/eventmask`: if state active and `!POLLIN` requested, update
    registered mask; if `POLLIN`: mark registered, arm raw RECVMSG only when
    `!raw_eof && !local_read_shut && !recv_stalled && !recv_inflight &&
    BIO_ctrl_pending(rbio) < 64 KiB && (tp_events & IN)`; mask POLLIN from
    poll events while raw recv is in flight, raw_eof/local_read_shut, or
    tport-stalled; strip POLLHUP in both branches (including the branch
    without POLLIN); keep POLLERR handled by active wakeup/error CQEs.
    POLLOUT is deferred (masked + `defer_pollout`) while
    `sipu_tls_send_full(st)` (unified outbound budget) or `defer_pollout`
    is set, and restored only when the unified outbound accounting is empty
    (all plaintext, wbio, ciphertext FIFO and in-flight ciphertext retired),
    reusing the TCP no-spin rule. Active hooks never use TCP
    `sipu_stream_send_full`/TCP fallback_state; port_lost/mismatch takes the
    TLS error/close policy below.
  - `deregister`: clears registered and cancels an in-flight raw recv token
    only when the tport is actually deregistering.
  - `port_deinit`: see teardown section below.
  - `tport_stall`/`tport_continue` called from parse callbacks update
    `tp_events` and call active `vtp_set_events`, which only updates the poll
    mask and sets a pump reason; it does not recursively call the pump or
    lose an already-armed raw recv CQE.
- Active `vtp_wakeup`: handles `SU_WAIT_ERR` via tport_error_event and raw
  error state; ignores/does not call tport_hup_event on HUP (HUP stripped and
  raw FIN/EOF handled by CQE/raw_eof); schedules/arms pump for OUT/IN; never
  calls upstream TLS events.

## TLS pump, reentrancy and budget

- Pump state: `in_pump`, `pump_pending`, `pump_reasons` bitmask. Entry points
  set reasons and call `sipu_tls_pump(st)` only when `!in_pump`; while
  `in_pump` they return. Pump holds a state ref, revalidates `st->tp`/zombie/
  closed/port_lost after every callback and `tport_recv_event`, and loops
  while reasons remain. `vtp_send`/`vtp_shutdown` are enqueue/flag-only while
  a pump/SSL call is active; no recursive `SSL_read`/`SSL_write`.
- Receive: raw RECVMSG CQE bytes -> `BIO_write(rbio,...)`; CQE 0 sets
  `raw_eof=1` and stops rearming; error CQE reports via tport_error_report.
  Pump drains `SSL_read` into an owned bounded plaintext buffer (64 KiB) away
  from parser callbacks; after SSL calls return it delivers plaintext via
  `tport_recv_event` and shim `vtp_recv` using `tport_recv_iovec` /
  `msg_recv_commit` / dump & capture (decrypted plaintext only; 1.13.17
  direct `tport_capt_msg`, 1.13.18+ via `tport_deliver`, matching TCP).
  `again > 1` while more plaintext is pending; `vtp_recv` consumes one chunk
  and returns 1 when plaintext buffer empty so tport_recv_event exits before
  the pump calls `SSL_read` again. Raw RECVMSG only rearmed when bound above
  holds; `SSL_pending` drained after activation and before rearm.
- Error/EOF mapping (operational):
  - `SSL_get_error` immediately after each call. `WANT_READ`/`WANT_WRITE` set
    pump reasons and arm raw receive/send; never report error.
  - Raw FIN is classified externally so the SSL object stays usable for a
    synchronous reply and close_notify; rbio memory-BIO EOF return remains
    -1 throughout (never set to 0 and never call `SSL_read` into OpenSSL's
    fatal unexpected-EOF state):
    * On `raw_eof`, pump drains decryptable records and `SSL_pending`
      plaintext via `SSL_read`; if `ZERO_RETURN` is observed, record clean
      peer close_notify (`close_notify_rx`, increment
      `tls_close_notify_rx`) and EOF.
    * When `SSL_read` then returns `WANT_READ` (empty/partial rbio, no
      close_notify), pump stops calling `SSL_read` and classifies the stream
      as transport truncation EOF itself. The partial record stays inside
      SSL/rbio and is never fed to the SIP parser; a partial `tp_msg` is
      committed with `eos=1` once. Because no fatal SSL error was generated,
      later `SSL_write` for the EOF-generated reply and `SSL_shutdown` for
      close_notify remain valid on the same SSL object.
    * Any `SSL_ERROR_SSL` (malformed alert/record, protocol alert) or
      non-EOF `SSL_ERROR_SYSCALL` returned before that point reports through
      `tport_error_report` and sets `local_abort`; `ERR_clear_error` clears
      expected WANT paths.
    * Tests on OpenSSL 3.0.15 cover: (a) raw FIN after a complete record with
      synchronous 400 reply, asserting the peer receives the complete 400
      then clean close_notify (not unexpected EOF); (b) raw FIN with a
      truncated TLS record classified as transport EOF; (c) malformed
      alert/record + FIN classified as error, not EOF. OpenSSL 1.1 uses the
      same external raw_eof classification (no 3.x-only reason constant).
  - Partial TLS records stay inside SSL/rbio and are never fed to SIP parser.
    EOF commits a partial `tp_msg` with `eos=1` exactly once; duplicate EOF
    delivery is suppressed. EOF is deferred while plaintext, wbio, ciphertext,
    in-flight cipher, or tport `tp_queue` nonempty and requires registered,
    non-closed tport; post-EOF sends are accepted while EOF pending if
    `SSL_write` succeeds. If `SSL_write` for a post-EOF reply returns
    `SSL_ERROR_WANT_READ` while `raw_eof` is set (no raw receive can be
    armed/consumed), apply the same bounded outcome as `how == 0` WANT_READ:
    drain already-produced wbio/ciphertext, drop the blocked plaintext and
    remaining FIFO entries with `tx_errors`, increment `tls_errors`, report
    through `tport_error_report`, set `local_abort`, and stop the pump; never
    spin on WANT_READ. A fault-injection test forces `SSL_write` WANT_READ on
    a raw-FIN EOF-generated reply. If received close_notify makes `SSL_write`
    fail, report error/drop with accounting; raw FIN half-close allows the
    ordinary EOF-generated 400 reply test.
- Outbound budget and admission (single reservation invariant):
  - `TLS_LIMIT = 4 MiB`; `TLS_CLOSE_NOTIFY_RESERVE = 512`;
    `TLS_OOB_RESERVE = 65536` (headroom for OpenSSL-generated records not tied
    to an application chunk: TLS 1.3 NewSessionTicket/KeyUpdate, TLS 1.2
    handshake/renegotiation messages); `TLS_APP_LIMIT = TLS_LIMIT -
    TLS_OOB_RESERVE`; `TLS_RECORD_OVERHEAD_BOUND = 512` bytes per <=16 KiB
    plaintext chunk. A message of `n > 0` bytes is split into
    `chunks(n) = (n + 16383) / 16384` records, each with a 512-byte
    expansion reserve: `reserve(n) = chunks(n) * 512` (no extra `+1`).
    Unified accounting
    `A = plaintext_pending_bytes + reserved_expansion +
     BIO_ctrl_pending(wbio) + ciphertext_fifo_bytes +
     ciphertext_inflight_bytes + close_notify_reserve`, where
    `BIO_ctrl_pending(wbio)` includes any OOB ciphertext currently in wbio and
    `close_notify_reserve` is 512 while the state is active and close_notify
    has not yet been emitted or skipped, then 0.
  - Admission of a message of length `n`: require
    `A + n + reserve(n) <= TLS_APP_LIMIT` and plaintext count < 128. If
    `n + reserve(n) + TLS_CLOSE_NOTIFY_RESERVE + TLS_OOB_RESERVE >
    TLS_LIMIT`, the single message can never fit and returns fatal `EMSGSIZE`;
    otherwise capacity rejection returns EAGAIN (tport queues on POLLOUT;
    stream POLLOUT deferral above). Because `A` includes wbio pending, OOB
    records consume the 64 KiB headroom and can temporarily push `A` up to
    `TLS_LIMIT`; pump enforces the absolute invariant after every SSL call:
    `A <= TLS_LIMIT` (otherwise accounting overflow is a fatal error:
    report/local_abort/drop).
  - Close_notify reserve transition: at successful close_notify emission (see
    shutdown section) the 512 reserve is atomically retired while actual alert
    ciphertext enters wbio: `A_after = A_before - 512 + actual_alert` with
    `actual_alert <= 512`, so `A_after <= A_before <= TLS_LIMIT`; when
    close_notify is skipped (local_abort/error/no alert),
    `close_notify_reserve` is cleared to 0. Drained state returns `A == 0`;
    admission/backpressure resumes then. Tests cover near-cap/OOB-full plus
    close_notify boundary and assert `A` bounded during and 0 after drain.
  - Pump conversion invariant and reserve lifecycle: when writing a chunk of
    `c <= 16384` bytes from the plaintext head, the chunk's own 512-byte
    reserve is already in `A` (part of the message's `reserved_expansion`).
    At a successful full-chunk `SSL_write` return that moves the chunk's
    newly generated ciphertext into `wbio`, the shim atomically retires the
    chunk from the plaintext queue and subtracts its 512 reserve, then
    recomputes `A` from actual `BIO_ctrl_pending(wbio)`. The application
    contribution is `A_after_app = A_before - c - 512 + actual_app`, where
    `actual_app <= c + 512` under the one-application-record-per-`c`-chunk
    precondition: the shim never changes OpenSSL's `max_send_fragment`
    (upstream default <=16384) and never enables padding; 512 bytes per
    <=16 KiB record is a guaranteed upper bound for TLS 1.2 CBC/AEAD and
    TLS 1.3 records (5-byte header + explicit IV up to 16 + HMAC/tag up to
    48 + padding up to 255 + length byte ~317 max; asserted for selected
    cipher suites in the TLS test). If OpenSSL splits a chunk into extra
    records or emits OOB records, the excess ciphertext is charged to
    `TLS_OOB_RESERVE` and bounded by the absolute `A <= TLS_LIMIT` check
    (growth beyond the headroom is the fatal accounting overflow above);
    tests cover a deliberately small `max_send_fragment` if configurable and
    assert boundedness. Thus normal conversion neither double-counts reserve
    plus ciphertext nor exceeds the limit, and after draining the final chunk
    `reserved_expansion` returns to 0, wbio drains to ciphertext, and
    `A` reaches 0. On WANT_READ/WANT_WRITE no retire/subtract occurs.
    Upstream mode is ACCEPT_MOVING_WRITE_BUFFER without
    ENABLE_PARTIAL_WRITE; a defensive positive partial return `0 < p < c` is
    treated as a fatal library anomaly: report through `tport_error_report`,
    set `local_abort`, drop the chunk/remaining plaintext with `tx_errors`,
    and stop the pump (never carry reserve across a partial split); a
    fault-injection test covers this path. Tests assert `A==0` after drain
    and after EAGAIN/EMSGSIZE recovery (via test hook), cover effective
    exact-cap and just-below-cap messages plus 16384/16385/32768 chunk
    boundaries with a reading peer and with raw backpressure, and exercise
    TLS 1.3 tickets/KeyUpdate and TLS 1.2 renegotiation-generated records
    alongside plaintext asserting `A` stays bounded and returns to 0.
  - Like TCP, `TP_AI_CLOSE`/`TP_AI_SHUTDOWN` flags are cleared from
    `msg_addrinfo(msg)->ai_flags` when the plaintext message is accepted and
    tracked per FIFO entry in shim state, so upstream `tport_send_msg()`
    cannot call `tport_shutdown0`/`tport_close` before the accepted plaintext
    is encrypted and its ciphertext drained; the close/shutdown intent is
    applied through the active `vtp_shutdown` path only after the FIFO and
    alert ordering rules complete. Tests cover TLS `TP_AI_CLOSE` and
    `TP_AI_SHUTDOWN` responses.
  - Pump drains `wbio` to stable owned ciphertext buffers after every
    `SSL_read`/`SSL_write` return (successes included). Ciphertext FIFO cap
    is 4 MiB / 512 entries; partial SENDMSG resubmits tails; no SQE points
    into wbio. `SSL_write` WANT_READ arms raw receive; WANT_WRITE drains
    wbio and retries. KeyUpdate/NewSessionTicket writes are flushed by the
    drain-after-every-call rule.

## Shutdown, close_notify, ownership and teardown

- Local shutdown state:
  - Add `tls_local_shut_pending`, `tls_shut_how`, `tls_close_queued`,
    `tls_close_notify_tx_done`, `tls_local_read_shut`.
  - Active `vtp_shutdown(how==0)`: set `local_read_shut=1`, cancel/mark any
    in-flight raw recv (ECANCELED or later CQE 0/error is ignored while
    `local_read_shut`, never classified as peer FIN/close_notify), apply
    `shutdown(io_fd, SHUT_RD)` immediately, do not send close_notify, do not
    wait on outbound queues; pending writes continue and drain with no write
    FIN. If a pending `SSL_write` then returns `SSL_ERROR_WANT_READ` (e.g.
    TLS 1.3 post-handshake KeyUpdate/state transition) while the read side is
    locally shut, the pump cannot arm/consume raw input: it must not retry or
    hang. Bounded outcome: drain any ciphertext already in `wbio` to the
    ciphertext FIFO and flush it, drop the remaining plaintext/FIFO entries
    with `tx_errors`, increment `tls_errors`, report the write failure via
    `tport_error_report`, and stop the pump (no further SSL_write retries
    for that state). A fault-injection test forces `SSL_write` WANT_READ
    after `how == 0` with pending plaintext and asserts bounded error/drop
    without hang or leaked queues.
  - Active `vtp_shutdown(how>0)`: set `tls_local_shut_pending`/`tls_shut_how`;
    reject new `vtp_send` plaintext with EPIPE/close_queued while local
    shutdown pending (except the already-defined post-peer-EOF case only when
    no local shutdown was requested). Wait for plaintext FIFO empty, then
    emit close_notify:
    * Deterministic single transition: `close_notify_pending`. Preconditions:
      plaintext FIFO empty and pump drains wbio to the ciphertext FIFO first
      so `wbio_pending_before == 0`. Call `SSL_shutdown(ssl)`; if `ret <= 0`,
      classify `SSL_ERROR_SSL`/`SYSCALL` fatal errors **before** any
      wbio-growth test (a fatal error may queue a fatal alert; mark
      `local_abort`, report, drain already-produced ciphertext, drop
      remaining with `tx_errors`, clear `close_notify_reserve`, and never
      mark close_notify emitted). Mark `close_notify_emitted` and increment
      `tls_close_notify_tx` only when:
      - `ret == 1` or `ret == 0` (close_notify successfully dispatched;
        `0` means sent and waiting peer close_notify, not waited for); or
      - `ret == -1`, `SSL_get_error` is exactly `WANT_READ` or `WANT_WRITE`
        (non-fatal), and `BIO_ctrl_pending(wbio) > 0` confirms alert bytes
        entered wbio after the drained precondition.
      `SSL_SENT_SHUTDOWN` alone is not sufficient (set before dispatch can
      return WANT_WRITE). On that emission transition atomically retire the
      512-byte `close_notify_reserve` and count actual alert bytes in wbio
      (`A_after = A_before - 512 + actual_alert`, `actual_alert <= 512`);
      on skipped/failed alert paths clear the reserve to 0. The reserve
      guarantees close_notify fits at budget cap. On non-fatal `-1`
      WANT_WRITE drain wbio once and retry once; if the retry still does not
      satisfy the emitted test, take the bounded failure path (report error,
      drain already-produced ciphertext, drop remaining with `tx_errors`,
      mark `local_abort`). On non-fatal `-1` WANT_READ without wbio growth,
      allow one bounded retry after any pending raw read/post-handshake pump,
      then take the same bounded failure path. Bounded failure never retries
      indefinitely or waits for peer close; there is no "proceed without
      confirmed emission" path. Every `how > 0` failure path (fatal error or
      bounded failure), after bounded draining/dropping of produced ciphertext
      and plaintext with accounting, still applies the requested
      `shutdown(io_fd, how)` exactly once (and for `how >= 2` preserves the
      same deferred tport-close/deinit cleanup handoff). `local_abort` only
      suppresses close_notify emission; it never suppresses the requested
      socket shutdown/FIN. Tests force `SSL_shutdown` WANT_WRITE, WANT_READ
      and fatal errors with pending ciphertext and assert the peer observes
      the requested FIN/close promptly.
    * After alert emitted, drain wbio -> ciphertext FIFO; once plaintext
      empty, wbio pending 0, ciphertext FIFO and in-flight empty, apply
      `shutdown(io_fd, how)`. `how>=2` leaves SSL/tls_t cleanup to deinit.
      Upstream `tport_tls_shutdown` is never called active.
  - EOF-triggered path trace: peer close_notify or raw FIN sets EOF, deferred
    until outbound queues/tp_queue drain, then EOF delivered; synchronously
    generated reply is already in plaintext FIFO and ordered before deferred
    shutdown; `tport_recv_event()` then calls `tport_shutdown0(...,2)` /
    `tport_close()` which invokes active `vtp_shutdown(2)`. The reciprocal
    close_notify is sent whenever the local write half performs a graceful
    `how>0` shutdown and close_notify has not already been emitted, including
    the raw-FIN half-close EOF-truncated 400-reply path, because the local
    write side is clean and the peer must observe application ciphertext
    followed by a TLS close_notify rather than truncation. It is skipped only
    when `local_abort=1` (local fatal TLS/protocol error requiring immediate
    close) or when close_notify was already emitted. Resulting alert
    ciphertext drains through `g_draining` using owned SSL/`io_fd` without
    depending on a live tport/callbacks after `tp_closed`. Tests assert the
    peer receives the complete 400 response followed by clean TLS close (not
    unexpected EOF) on the EOF-truncated request path.
- Ownership and cleanup order:
  - Active wrapped `vtp_deinit_secondary`: never activates. Read
    `tlstp_context`/`tlstp_buffer`, set `tlstp->tlstp_context = NULL`, record
    state owns `tls_t`/SSL (mark `owns_tls=1`, zombie/`tp=NULL`), then call
    original deinit (frees `tlstp_buffer`, skips TLS free). If `in_pump` is
    non-zero (deinit triggered reentrantly from an application callback
    during `tport_recv_event` plaintext delivery) or any queues/op/draining
    work remain, do not call `SSL_free`/`su_home_unref` here: the pump holds
    a state reference, revalidates `st->zombie` after every callback, stops
    touching `tp`/upstream-style delivery, and performs cleanup only at
    pump exit when no pump/SSL call is active; if queues/ciphertext still
    need draining, the state enters `g_draining` and cleanup happens on
    drain completion. Synchronous cleanup is safe only when `!in_pump`,
    `ops==0`, and all queues are empty. Exactly-once cleanup guard
    `tls_freed` prevents duplicate free. Supported reentrant teardown:
    the receive callback may call `tport_shutdown(tp, 2)`/close the secondary
    (setting closed/deferred zap) or schedule tport destruction after the
    pump returns; upstream master/secondary `tport_destroy()` from inside the
    receive callback is not supported by upstream tport lifetime
    (`tport_deliver`/`tport_parse` stack frames still use `self`), and the
    shim state reference protects only shim state/SSL, not tport memory.
    The ASAN test closes/shuts the secondary and defers destroy until after
    pump return, asserting no shim UAF and exactly-once SSL cleanup. Shim cleanup order exactly once: (1) ensure no pump/SSL call
    active and no callbacks reference state; (2) `SSL_free(ssl)` (releases
    SSL's internal ctx ref and rbio/wbio); (3) release context:
    `SSL_CTX_free(tls->ctx)` for non-slave master original ref if type
    master, plus one `SSL_CTX_free(tls->ctx)` for the activation
    `SSL_CTX_up_ref` on both master/slave (slave's original ctx ref belongs
    to primary and is not freed; activation up_ref keeps ctx alive even if
    primary is destroyed first—tested with primary destroy during drain);
    (4) `su_home_unref(tls->home)` (`home` is an array member; pass the
    `su_home_t *` address as `tls->home` decays, avoiding an incompatible
    pointer-to-array warning). `tls->subjects` is aliased to
    `tport->tp_subjects`; after detach the shim never dereferences subjects
    and tport teardown ownership is unchanged. Never call upstream
    `tport_tls_free`/`tls_free` on an active swapped SSL (its `SSL_shutdown`
    loop would spin on memory BIOs).
  - Inactive/fallback deinit destroys shim state then forwards original
    deinit, which frees TLS; wrapped deinit tolerates upstream
    `tport_tls_shutdown(how>=2)` having already cleared context/buffer.
- Port teardown and mismatch:
  - Active port_deinit: do not remove/free state while live tport references
    `tlstp_context`; mark `port_lost=1`, clear `st->port`, stop raw
    arming/submits, drop shim plaintext/ciphertext queues with `tx_errors`,
    close io_fd as appropriate; pending async callbacks complete via existing
    port drain with no new submits. Pending `wbio` bytes are SSL-owned memory
    and are not reset (no BIO_ctrl clear is required; they are released only
    by `SSL_free()` during deinit cleanup and are intentionally excluded from
    `tx_errors`, which counts shim plaintext/ciphertext FIFO entries dropped;
    observability tests assert that split explicitly). State/SSL stays in hash until tport deinit
    ownership transfer above. Wrappers on port_lost report error/close and
    never forward upstream TLS. Inactive/fallback states detach record only.
  - Active fd/port mismatch: report tport error, drop TLS queues with
    accounting, close io_fd, keep state/SSL until deinit frees; never call
    socket-BIO TLS methods. Inactive handshake mismatch leaves legacy path
    untouched. `sipu_state_free` closes io_fd/frees shim buffers and frees
    owned tls/SSL exactly once via cleanup order above.

## Observability and tests

- Counters: `tls_handshakes`, `tls_active_states`, `tls_ssl_read_calls`,
  `tls_ssl_write_calls`, `tls_rx_plain_bytes`, `tls_tx_plain_bytes`,
  `tls_raw_rx_bytes`, `tls_raw_tx_bytes`, `tls_want_read`,
  `tls_want_write`, `tls_close_notify_tx`, `tls_close_notify_rx`,
  `tls_fallback_activate`, `tls_fallback_missing_symbols`, `tls_errors`,
  `tls_off_thread_calls`. `tls_handshakes` counts successful shim
  activations after legacy handshake completion (one per activated
  connection); failed activation counts in `tls_fallback_activate`. (`tls_records` is intentionally not claimed; SSL
  calls do not expose exact record counts.) Existing raw io_uring counters
  count ciphertext reads/writes on `io_fd`. `can_unload()` stays false once
  any vtable installs.
- Local TLS test env (aarch64-linux-musl, local builds only): OpenSSL 3.0.15
  headers `/tmp/openssl-install/include`, archives
  `/tmp/openssl-install/lib/libssl.a` + `libcrypto.a`; TLS-enabled sofia-sip
  1.13.20 headers `/tmp/sofia-tls-install/usr/local/include/sofia-sip-1.13`,
  archive `/tmp/sofia-tls-install/usr/local/lib/libsofia-sip-ua.a`;
  TLS-enabled 1.13.17 headers/archive under `/tmp/sofia-tls-install17`.
  Exact link order:
  `test_io_uring_tport.c sofia_io_uring_port.c sofia_io_uring_tport.c
  libsofia-sip-ua.a libssl.a libcrypto.a -lpthread -ldl` with the shared
  strong-anchor/`-Wl,--undefined` rule for all table symbols. No-TLS builds
  use existing archive and no OpenSSL and must pass with
  `tls_fallback_missing_symbols`/zero TLS counters.
- Deterministic cert fixtures: embedded test-only self-signed PEM certs/keys/
  CAs written at runtime to a mkdtemp dir via `TPTAG_CERTIFICATE`/verify tags,
  removed after; no real credentials. Verify-none and verified client/server
  paths.
- Path proof/fault injection (`SIPU_TEST_STANDALONE`): hooks report per-tport
  TLS mode/active/bio ownership/queue depths and can one-shot replace resolved
  `SSL_read`/`SSL_write` pointers to return WANT_READ/WANT_WRITE, force
  activation dup/BIO/refresh allocation failure, and report `bio_con == NULL`
  etc; per-test deltas of raw io_uring RX/TX and `tls_*_plain_bytes` advance
  with expected relationships (cipher bytes > plain bytes; activation hook
  active), no `LD_PRELOAD` reliance. Real TLS 1.3 KeyUpdate trigger: add
  optional test-only `SSL_key_update` symbol (resolved when available; if
  absent test fails/skips explicitly) and call it from test to produce a
  post-handshake key update record; NewSessionTicket wbio flush is covered by
  default TLS 1.3 handshake tickets. WANT-state wrappers cover forced retry
  paths deterministically.
- Required tests before merge: TLS 1.2 and 1.3 (where configurable) client/
  server handshake/request/reply incl ALPN unchanged, session resumption/
  tickets; immediate app data coalesced with Finished; multiple/partial/
  coalesced records and >16 KiB large messages; READ/WRITE WANT retries;
  KeyUpdate/tickets wbio flush; clean close_notify+FIN vs raw FIN/truncation
  (complete record, truncated record, malformed alert+fin) with external
  raw_eof classification (any OpenSSL version returning a non-fatal
  syscall/EOF while raw_eof maps to transport EOF); half-close + pending
  response and EOF-truncated synchronous 400 reply asserting clean
  close_notify on peer (not unexpected EOF); defensive partial SSL_write
  return fault test; TLS 1.2 renegotiation explicitly verified in its
  library-default state (OpenSSL 3 default disabled -> error/unchanged, not
  newly enabled); receive-callback close/shutdown of the secondary plus
  deferred tport destroy after pump return (ASAN; direct master/secondary
  tport_destroy in callback is unsupported upstream);
  TLS1.3 tickets/KeyUpdate and TLS1.2 handshake OOB growth budget tests;
  near-cap/OOB-full plus close_notify boundary budget test; shutdown how 0/1/2 incl local read
  shutdown with in-flight recv and pending writes, plaintext/wbio/cipher/
  in-flight/tp_queue combos, close_notify bounded WANT handling; port teardown
  and fd/port mismatch with live SSL and primary-destroyed-during-drain; pre/
  post-swap activation failures; handshake failure/bad certificate/peer reset
  during handshake and after activation; receive backpressure/tport_stall;
  exact/just-below effective cap and backpressure progress; EAGAIN/EMSGSIZE
  recovery; weak/TLS symbol absent no-TLS static/shared, TLS static/shared,
  version mismatch; off-thread forked-child test verifying the test-only
  abort guard fires before SSL/state access (root-thread contract audited,
  not a runtime rejection path); ASAN+UBSAN, no-STUN, strict Linux-target
  compile, host macOS build, and independent expert review.

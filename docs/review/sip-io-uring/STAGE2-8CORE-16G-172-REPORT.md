# SIP control-plane io_uring report on 8-core / 16 GiB constrained 172 host

Date: 2026-12-16.  Source: branch `feature/sip-io-uring-packet` at
`9ba6b3de4ce744bd466409ab4ff701e4f9a8715e` (clone under
`/storage/wosai/fs-8c16` on 172).  Scope: SIP signaling control-plane
packet-level io_uring (`mod_sofia` `sofia_io_uring_port` /
`sofia_io_uring_tport`), complementary to the RTP media-dataplane report in
`docs/review/media-dataplane/STAGE1-8CORE-16G-172-REPORT.md`.

## Environment and build

- Same host and 16 GiB cap as the media report: `172.19.68.217`
  (`tap-ai-002`, Ubuntu 22.04, kernel `5.15.0-113-generic`, gcc 11.4.0,
  Xeon Gold 6133 2.50 GHz, 80 logical CPUs).  This control-plane run uses a
  distinct 8-CPU scope: `systemd-run --scope -p AllowedCPUs=0-7
  -p MemoryMax=16G` (memory.max 16 GiB, pids.max 115110, nproc 8); unlike
  the media run (`AllowedCPUs=0-31` with FS pinned via `taskset -c 0-7` and
  peers on 8-31), the standalone SIP tests need no peer pinning and run
  entirely on CPUs 0-7.  Provenance: `8c16g-data/provenance.txt`.
- SIP stack: `sofia-sip-ua` 1.13.20 from
  `/storage/wosai/fs-deps/prefix` (libsofia-sip-ua.so.0.6.0 SHA-256
  `287274d9524f32f85e22ca007a67ea1b28a09a35256cbb41139d2310f9aada2a`).
  Both test binaries are standalone (`-DSIPU_TEST_STANDALONE`, stub
  `switch.h`), linking only sofia-sip (and OpenSSL for the TLS test); they do
  not link `libfreeswitch.so`.
- Tests built from the branch with `make -C src/mod/endpoints/mod_sofia`
  overriding `CFLAGS="-g -O2 -Wno-error=pedantic"` (gcc 11 otherwise rejects
  existing dlsym pointer-to-function casts under `-Werror -pedantic`;
  no product source was changed; compiler/flags/build logs and hashes are
  retained in `8c16g-data/provenance.txt` and `*_build.log`).  Binaries:
  `test_io_uring_tport` SHA-256
  `c463fb877c79350da6cb156a95babb819bfad4d1f0664a3a4edbd4c00f54b42d`,
  `test_io_uring_tls` SHA-256
  `260d2365da3873c61b75fbb37536aadeefaad9c769038f58af0bf3fb904dfba3`.

## Results on the 8-core / 16 GiB scope

1. `test/test_io_uring_tport_modes.sh` with `TEST_REQUIRE_URING=1`: exit 0,
   all six modes `PASS tport io_uring smoke` (log:
   `8c16g-data/test_io_uring_tport_modes.log`):
   - packet mode: `enabled=1 installed=1`; UDP/TCP/TLS tport vtables
     installed; `rx_packets=46 rx_bytes=365689 rx_errors=0`;
     `tx_submitted=480 tx_completed=448 tx_bytes=28776757 tx_errors=2`;
     `arm_errors=2 submit_errors=0 send_queue_full=6`;
     `fallback: disabled=0 version=0 sigcomp=0 no_port=0 dup=0 arm=3`;
     `poll_filtered=110 states_created=112 states_destroyed=112`;
     `su_port async: submitted=640 completed=640 cancelled=109
     cancel_pending=82 cancel_sqe=27 pending=153 wakeups=107`.
     The `tx_errors=2` come from the existing port-deinit zombie stream
     completion case dropping two queued FIFO messages (`tx_errors` +2);
     `arm_errors=2` / `fallback arm=3` come from the forced receive-arm
     failure fault hook; the oversize case itself yields zero `tx_errors`
     (see `STAGE2-TCP-TEST-EVIDENCE.md`).  These are documented expectations,
     not unexpected failures.
   - epoll fallback mode: PASS, `no_port=94`, zero packet/state counters.
   - disabled, default, invalid-token and su_port-disabled modes: PASS with
     their expected zero/fallback counters.
2. `test/test_io_uring_tls`: exit 0, `PASS tls io_uring smoke`
   (log: `8c16g-data/test_io_uring_tls.log`):
   - `packet_io: enabled=1 installed=1`; `rx_packets=520 rx_bytes=7501554
     rx_errors=0`; `tx_submitted=514 tx_completed=514 tx_bytes=7498619
     tx_errors=2`; `arm_errors=0 submit_errors=0 send_queue_full=1`;
     `fallback: disabled=0 version=0 sigcomp=0 no_port=0 dup=0 arm=0`;
     `states_created=13 states_destroyed=13`;
     `tls: handshakes=12 active=0 ssl_read_calls=527 ssl_write_calls=510`;
     `rx_plain_bytes=7487438 tx_plain_bytes=7487295 raw_rx_bytes=7501554
     raw_tx_bytes=7498619`;
     `tls: fallback_activate=1 fallback_missing=0 errors=3 off_thread=0`;
     `su_port async submitted=1044 completed=1044`.
   - `tx_errors=2`, `tls errors=3` and `fallback_activate=1` are the existing
     documented fault-injection/fallback expectations in
     `STAGE2-TLS-TEST-EVIDENCE.md`: the first fatal case is the defensive
     positive partial `SSL_write` returning fatal EIO, and the read-shut
     active-client case drops the blocked second reply (`tls_errors` +1,
     `tx_errors` +1 in that record); the third TLS error comes from the
     forced `SSL_shutdown` WANT_READ bounded-failure case, and forced
     pre-swap activation failure increments `fallback_activate`.  They are
     not unexpected failures.

## Scope limitation

These are functional/lifecycle/SIP-over-UDP/TCP/TLS transport tests of the
control-plane io_uring path on the constrained 8-core/16 GiB environment.
No SIP transactions/sec, p50/p99 response latency, syscall-count or
CPU-per-1000-OPTIONS/INVITE performance benchmark was run here; the Stage 2
README lists that benchmark as separate remaining work, and the Stage 1 RTP
media-plane 10x thresholds do not apply to SIP signaling.  Existing Stage 2
UDP/TCP/TLS functional evidence from the local Linux VM remains in
`STAGE2-TEST-EVIDENCE.md`, `STAGE2-TCP-TEST-EVIDENCE.md` and
`STAGE2-TLS-TEST-EVIDENCE.md`.

## Artifacts

Logs, build logs and provenance are under
`docs/review/sip-io-uring/8c16g-data/`.

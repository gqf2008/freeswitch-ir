# SIP full-call TCP/TLS final code decision and evidence

Date: 2026-12-16.  This is the corrected final report for the TCP/TLS
stream optimization work.  It replaces earlier drafts that mixed a tport
microbenchmark with an incorrectly selected SIPp scenario and with
non-quiesced FreeSWITCH CPU samples.

## Final decision

- **TCP direct send: reverted.**  It improved the isolated tport benchmark
  but did not improve the complete FreeSWITCH TCP call result.  The final
  code keeps the previously reviewed io_uring optimization, not the TCP
  direct fast path.
- **TLS direct ciphertext send: retained.**  With no older cipher in flight,
  a nonblocking write completes immediately; partial writes advance
  `c->sent` and use the existing io_uring path; EAGAIN/EINTR also falls back,
  and other errors use `sipu_tls_fail`.
- `tx_sync` / `tx_sync_bytes` distinguish direct sends from async
  `tx_submitted` / `tx_completed`.  `rx_packets` is a receive-batch count,
  not a SIP message count.  The stream oracle requires
  `tx_completed == tx_submitted` and `tx_sync + tx_submitted == 42000`.
- Test-only hooks preserve async FIFO/backpressure/zombie coverage and add
  deterministic TLS partial-write/EAGAIN/EINTR checks for byte ordering,
  accounting and shutdown behavior.

## Environment and full-call workload

- Host/scope: `172.19.68.217` (`tap-ai-002`, Xeon Gold 6133 2.50 GHz,
  Linux 5.15.0-113-generic), `systemd-run --scope -p AllowedCPUs=8-15
  -p MemoryMax=16G` (8 CPUs, 16 GiB cap).
- Final source `src/mod/endpoints/mod_sofia/sofia_io_uring_tport.c` and
  current test/binary hashes are in `validation-fastpath-data/SOURCE-HASHES.txt`.
- SIPp standard `uac`: INVITE -> 100/180/200 -> ACK, 50 ms pause, client BYE
  -> 200 OK.  FreeSWITCH dialplan `answer` + `park`.
- Two SIPp clients per run, TCP `t1` / TLS1.2 `l1` persistent connection per
  client, aggregate target 500 calls/s, 1000 warmup calls.
- **Quiescence gate:** after warmup and after measured SIPp completion, the
  harness waits with a bounded timeout for `show calls count` to reach zero
  before CPU/timing/stat samples.  `calls_after.txt` is `0 total.` in every
  final run, so FS CPU includes complete teardown and does not include
  warmup teardown.
- `park` with no RTP has an approximately five-second media-read/hangup
  wait.  Completed rate is therefore not a maximum-capacity claim.  Primary
  metrics are INVITE RTT percentiles and FS process user+sys CPU per
  completed call.  RTT values are SIPp millisecond measurements (some are
  fractional).

## Full FreeSWITCH results

### TCP three-way comparison (6 interleaved rounds)

| backend | median completed calls/s | median FS CPU us/call | run-median p99 ms | run-median p999 ms | pooled mean ms | pooled p99 ms | pooled p999 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| TCP direct send (rejected) | 331.785 | 8182.0 | 22.0 | 52.0 | 7.796 | 108.0 | 256.0 |
| final code without TCP direct send | 331.785 | 8209.0 | 34.0 | 76.0 | 5.513 | 36.0 | 88.0 |
| epoll | 331.785 | 8211.0 | 20.0 | 50.0 | 8.112 | 108.0 | 172.0 |

The direct and reverted builds were run from separate module directories
with separate result directories and verified counters: direct
`tx_sync=18000`, reverted `tx_submitted=18000`.  This avoids the stale
binary/overwrite problems found in earlier experiments.  Logs:
`fs-sipp-three-data/{direct,revert,epoll}/`.

### TLS (12 interleaved rounds, final code with direct ciphertext send)

| backend | median completed calls/s | median FS CPU us/call | run-median p99 ms | run-median p999 ms | pooled mean ms | pooled p99 ms | pooled p999 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| io_uring | 220.264 | 8585.0 | 24.0 | 50.0 | 5.370 | 24.0 | 52.0 |
| epoll | 220.264 | 8577.5 | 28.0 | 52.0 | 5.497 | 28.0 | 52.0 |

A separate reverted-TLS run showed p99/p999 of 28/64 ms, so the direct
ciphertext path is retained based on the full-call comparison, not just the
microbenchmark.  Logs: `fs-sipp-fast-data/tls_1_*_c2/` (direct) and
`fs-sipp-tls-reverted-data/` (reverted).

All final runs completed their requested calls with zero SIPp failures and
with `show calls count = 0` before final sampling.  The accepted-backend
subset is 30000 reverted-TCP calls (6 x 5000) plus 24000 direct-TLS calls
(12 x 2000), i.e. 54000 completed calls.  Including the rejected direct-TCP
variant and epoll controls, the retained comparison contains 138000 calls
(90000 TCP across three variants and 48000 TLS across 12 A/B pairs).

## Stream microbenchmark (3 runs, median)

| scenario | io_uring tps | epoll tps | delta | CPU delta | p99 delta | p999 delta |
|---|---:|---:|---:|---:|---:|---:|
| TCP OPTIONS | 12689.413 | 13019.486 | -2.53% | +2.56% | -6.16% | +34.18% |
| TCP INVITE | 12700.050 | 12792.852 | -0.73% | +0.72% | -17.57% | -20.00% |
| TLS OPTIONS | 10037.571 | 7575.824 | +32.49% | -24.52% | -98.20% | -98.03% |
| TLS INVITE | 9985.925 | 7548.967 | +32.28% | -24.39% | -98.20% | -97.97% |

All 24 stream runs have `rc=0`; logs are in `bench-stream-fast-data/`.

## Validation

- `validation-fastpath-data/tport_final_decision.out`: `PASS tport io_uring smoke`.
- `validation-fastpath-data/tls_final_decision.out`: `PASS tls io_uring smoke`,
  including deterministic partial-write/EAGAIN/EINTR and shutdown checks.
- `validation-fastpath-data/modes_final_decision.out`: all 6 modes PASS.
- 24/24 stream runs `rc=0`.
- Full-call harness: `test/run_sofia_sipp_bench.sh`, included in `EXTRA_DIST`.

## Conclusion and limitations

- Final TCP behavior (without TCP direct send) has p99/p999 of 36/88 ms,
  versus 108/256 ms for the rejected direct path and 108/172 ms for epoll.
  The direct TCP path is not retained based on the three-way full-call test.
- Final TLS direct ciphertext send gives p99/p999 of 24/52 ms versus epoll
  28/52 ms and a 3-run microbenchmark improvement of about 32% throughput,
  24% lower CPU, and about 98% lower tail latency.
- These are loopback, persistent-connection, full NUA/dialog results, not a
  multi-host RTP-capacity or long-soak acceptance.  Full-call tail latency
  varies with host scheduling, so all raw rounds are retained and no blanket
  "always lower tail" claim is made.  No 10x control-plane speedup is claimed.

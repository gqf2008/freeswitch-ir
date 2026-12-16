# SIP control-plane TCP/TLS tport performance: io_uring vs legacy epoll/poll

Date: 2026-12-16.  This is the TCP/TLS follow-up to
`STAGE2-CONTROL-PLANE-PERFORMANCE.md` (UDP tport).  It measures the sofia-sip
tport stream request/reply transport, not the RTP media plane and not a full
NUA/SIPp transaction state machine.  The three-run results below are
exploratory point estimates on a constrained host without confidence
intervals; they are not a generalized performance claim.

## Environment, benchmark and build

- Host/scope: `172.19.68.217` (`tap-ai-002`, Xeon Gold 6133 2.50 GHz,
  Linux 5.15.0-113-generic), `systemd-run --scope -p AllowedCPUs=0-7
  -p MemoryMax=16G` (8 CPUs, 16 GiB memory cap).
- Source: branch `feature/sip-io-uring-packet` at `9ba6b3de4c`, plus
  `src/mod/endpoints/mod_sofia/test/sip_io_bench_stream.c` (SHA-256
  `ce01390c392bd6fc1048dc50a6f00eef94a8a755022a3b26573240df5b931441`)
  and the shared `test/tls_fixture_pem.h` fixture.
- Binary: `src/mod/endpoints/mod_sofia/test/sip_io_bench_stream`, built with
  the new Makefile target, SHA-256
  `6033e53872546b551834692c4c98a0124a5032445afe64ea02f117c8d515dbb0`.
- sofia-sip 1.13.20 (`libsofia-sip-ua.so.0.6.0` SHA-256
  `287274d9524f32f85e22ca007a67ea1b28a09a35256cbb41139d2310f9aada2a`),
  shim sources `sofia_io_uring_port.c` and `sofia_io_uring_tport.c`.
- Modes: `uring` installs both the io_uring `su_port` and the packet io_uring
  tport vtables (`FS_SIP_IO_URING_PACKET=on`); `epoll` sets `SU_PORT=epoll`
  and does not call `sipu_tport_install`, i.e. unmodified legacy epoll/poll
  tport vtables.  The `uring` results therefore reflect the combined
  io_uring `su_port` + packet tport stack, not the packet transport alone.
  This is not an upstream FreeSWITCH 1.10.12 binary benchmark.
- Workload: a sofia-sip tport server and client in one process/root/thread;
  client sends OPTIONS or INVITE with unique `Call-ID: bench-<n>`, server
  replies `SIP/2.0 200 OK`; window 64, 1000 warmup + 20000 measured
  requests per run (21000 requests and 21000 replies in total).  Connection
  reuse is per run, so this is stream request/reply throughput and latency,
  not handshake-per-request.  Warmup and measured traffic have a clean
  boundary; final CPU sampling is taken immediately after root destruction
  and before stats formatting/output for both modes.  Throughput uses the
  final reply timestamp.  Latency is request-to-reply time per Call-ID; CPU
  is total process user+sys for both client and server, not server-only CPU.
- Validation gates (all 24 runs exited 0): tport callback error counter must
  be zero after the final reply and after teardown; uring runs require
  `packet_io: enabled=1 installed=1`, all error/fallback counters zero,
  exact `tx_submitted=42000 tx_completed=42000` (2 x 21000 writes),
  `rx_packets=42000` for TCP, and for TLS positive SSL/plain/raw byte
  counters, `handshakes >= 2`, positive `ssl_read_calls`/`ssl_write_calls`,
  `rx_packets >= 42000` and
  `tls: fallback_activate=0 fallback_missing=0 errors=0 off_thread=0`.
  Logs are under `bench-stream-data/` with a trailing `rc=0` line.

## Results (3 runs per protocol/method/backend, median)

### TCP OPTIONS

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 11756.829 / 11549.391 / 11756.138 | 11756.138 | 84.9990 / 86.5245 / 85.0034 | 85.0034 | 125.0 | 132.0 | 145.0 |
| epoll/poll | 13010.880 / 12950.130 / 12969.008 | 12969.008 | 76.8246 / 77.1512 / 77.0498 | 77.0498 | 135.0 | 147.0 | 162.0 |
| **io_uring delta** | | **-9.35%** | | **+10.32%** | -7.41% | **-10.20%** | **-10.49%** |

Raw logs: `bench-stream-data/tcp_options_{uring,epoll}_{1,2,3}.log`.

### TCP INVITE

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 11555.530 / 11667.740 / 11702.189 | 11667.740 | 86.5087 / 85.6753 / 85.4195 | 85.6753 | 126.0 | 133.0 | 148.0 |
| epoll/poll | 12912.973 / 12836.097 / 12933.373 | 12912.973 | 77.3726 / 77.8390 / 77.2856 | 77.3726 | 139.0 | 147.0 | 161.0 |
| **io_uring delta** | | **-9.64%** | | **+10.73%** | -9.35% | **-9.52%** | **-8.07%** |

Raw logs: `bench-stream-data/tcp_invite_{uring,epoll}_{1,2,3}.log`.

### TLS OPTIONS

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 9371.918 / 9365.949 / 9386.758 | 9371.918 | 106.6530 / 106.7188 / 106.4829 | 106.6530 | 157.0 | 165.0 | 199.0 |
| epoll/poll | 7572.637 / 7623.959 / 7538.894 | 7572.637 | 131.9869 / 131.0747 / 132.5463 | 131.9869 | 8442.0 | 8595.0 | 8965.0 |
| **io_uring delta** | | **+23.76%** | | **-19.19%** | -98.14% | **-98.08%** | **-97.78%** |

Raw logs: `bench-stream-data/tls_options_{uring,epoll}_{1,2,3}.log`.

### TLS INVITE

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 9363.603 / 9364.905 / 9326.335 | 9363.603 | 106.7483 / 106.7022 / 107.1642 | 106.7483 | 157.0 | 166.0 | 203.0 |
| epoll/poll | 7612.563 / 7663.414 / 7563.822 | 7612.563 | 131.2586 / 130.3876 / 132.1820 | 131.2586 | 8399.0 | 8592.0 | 8950.0 |
| **io_uring delta** | | **+23.00%** | | **-18.67%** | -98.13% | **-98.07%** | **-97.73%** |

Raw logs: `bench-stream-data/tls_invite_{uring,epoll}_{1,2,3}.log`.

## Conclusion

- **TCP (exploratory 3-run sample)**: in this stream microbenchmark the
  io_uring stack measured -9.35% / -9.64% median throughput for OPTIONS /
  INVITE and +10.32% / +10.73% median CPU per request relative to the epoll
  control, with median p99/p999 latency about 8-10% lower.  No confidence
  intervals were computed.
- **TLS (exploratory 3-run sample)**: the io_uring stack measured +23.76% /
  +23.00% median throughput and -19.19% / -18.67% median CPU per request
  relative to the epoll control for OPTIONS / INVITE, with median p99/p999
  latency about 98% lower (median p50 about 0.16 ms versus about 8.4 ms for
  legacy epoll).
- Because `uring` includes both io_uring `su_port` and packet tport, these
  results do not isolate the packet transport contribution.  The large TLS
  latency difference is specific to this sofia-sip tport stream benchmark
  on the constrained host and should not be generalized to all TLS
  deployments or full NUA transaction workloads.
- There is no 10x control-plane speedup in these measurements.  The UDP
  results in `STAGE2-CONTROL-PLANE-PERFORMANCE.md` and the functional
  UDP/TCP/TLS tests in `STAGE2-8CORE-16G-172-REPORT.md` remain separate
  evidence.

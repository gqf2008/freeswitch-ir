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
  `535c8dbab657d45e762cecb77a5cc242bfd86e3d3984aea25a5ff4c871cb3a74`) and the shared `test/tls_fixture_pem.h` fixture.
- Binary: `src/mod/endpoints/mod_sofia/test/sip_io_bench_stream`, built with
  the new Makefile target, SHA-256
  `54a63c97ad88876949b8b2c6d2ad4b9b9e733399c1890e37cc33564f3012d7c5`.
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
| io_uring | 11554.489 / 11652.907 / 11663.821 | 11652.907 | 86.4848 / 85.7613 / 85.6911 | 85.7613 | 126.0 | 135.0 | 148.0 |
| epoll/poll | 12676.721 / 13091.524 / 12744.885 | 12744.885 | 78.8288 / 76.3888 / 78.4000 | 78.4000 | 140.0 | 150.0 | 165.0 |
| **io_uring delta** | | **-8.57%** | | **+9.39%** | -10.00% | **-10.00%** | **-10.30%** |

Raw logs: `bench-stream-data/tcp_options_{uring,epoll}_{1,2,3}.log`.

### TCP INVITE

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 11655.528 / 11583.170 / 11632.783 | 11632.783 | 85.7964 / 86.2853 / 85.8928 | 85.8928 | 126.0 | 135.0 | 156.0 |
| epoll/poll | 12698.727 / 12726.127 / 12603.236 | 12698.727 | 78.2491 / 78.5191 / 79.3093 | 78.5191 | 141.0 | 150.0 | 164.0 |
| **io_uring delta** | | **-8.39%** | | **+9.39%** | -10.64% | **-10.00%** | **-4.88%** |

Raw logs: `bench-stream-data/tcp_invite_{uring,epoll}_{1,2,3}.log`.

### TLS OPTIONS

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 9177.789 / 9207.806 / 9350.046 | 9207.806 | 108.8935 / 108.5024 / 106.8916 | 108.5024 | 159.0 | 168.0 | 210.0 |
| epoll/poll | 7652.143 / 7634.648 / 7596.519 | 7634.648 | 130.5876 / 130.8853 / 131.5386 | 130.8853 | 8373.0 | 8570.0 | 9100.0 |
| **io_uring delta** | | **+20.61%** | | **-17.10%** | -98.10% | **-98.04%** | **-97.69%** |

Raw logs: `bench-stream-data/tls_options_{uring,epoll}_{1,2,3}.log`.

### TLS INVITE

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 9241.542 / 9187.807 / 9304.857 | 9241.542 | 108.1520 / 108.7476 / 107.4501 | 108.1520 | 160.0 | 170.0 | 218.0 |
| epoll/poll | 7547.084 / 7490.222 / 7599.766 | 7547.084 | 132.4049 / 132.5157 / 131.4806 | 132.4049 | 8463.0 | 8874.0 | 16128.0 |
| **io_uring delta** | | **+22.45%** | | **-18.32%** | -98.11% | **-98.08%** | **-98.65%** |

Raw logs: `bench-stream-data/tls_invite_{uring,epoll}_{1,2,3}.log`.

## Conclusion

- **TCP (exploratory 3-run sample)**: in this stream microbenchmark the
  io_uring stack measured -8.57% / -8.39% median throughput for OPTIONS /
  INVITE and +9.39% / +9.39% median CPU per request relative to the epoll
  control, with median p99/p999 latency about 5-10% lower.  No confidence
  intervals were computed.
- **TLS (exploratory 3-run sample)**: the io_uring stack measured +20.61% /
  +22.45% median throughput and -17.10% / -18.32% median CPU per request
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

# SIP control-plane UDP tport performance: io_uring vs legacy epoll/poll

Date: 2026-12-16.  This is the first **control-plane performance** report
requested after the media-dataplane work.  It measures the sofia-sip tport
UDP request/reply transport, not the RTP media plane and not a full SIPp NUA
transaction state machine.

## Environment, benchmark and build

- Host/scope: `172.19.68.217` (`tap-ai-002`, Xeon Gold 6133 2.50 GHz,
  Linux 5.15.0-113-generic), `systemd-run --scope -p AllowedCPUs=0-7
  -p MemoryMax=16G` (8 CPUs, 16 GiB memory cap).
- Source: branch `feature/sip-io-uring-packet` at `9ba6b3de4c`, plus the new
  standalone benchmark `src/mod/endpoints/mod_sofia/test/sip_io_bench.c`
  (source SHA-256 `f0a30c34fc594010a8b7f1a532819e2e7cf25574bbbb828cd90aecb8aabc8f20`).
- Binary: `src/mod/endpoints/mod_sofia/test/sip_io_bench` built on 172 via the
  new `test/sip_io_bench` Makefile target, SHA-256
  `08c5d314d128eed895469c1fac4f588620c980c6e89a40140179c89d0ba492ba`.
- sofia-sip 1.13.20 (`libsofia-sip-ua.so.0.6.0` SHA-256
  `287274d9524f32f85e22ca007a67ea1b28a09a35256cbb41139d2310f9aada2a`),
  shim sources `sofia_io_uring_port.c` and `sofia_io_uring_tport.c` from the
  same branch.  No FreeSWITCH core is linked.
- Modes: `uring` (`FS_SIP_IO_URING_PACKET=on`) versus `epoll`
  (`SU_PORT=epoll`).  The epoll control deliberately does **not** call
  `sipu_tport_install()` and therefore uses the unmodified legacy sofia-sip
  epoll/poll tport vtables; it is not the shim-wrapped legacy path.  This is
  not an upstream FreeSWITCH 1.10.12 binary benchmark.
- Workload: a raw UDP client and a sofia-sip tport UDP server in the same
  process (server root/tport in its own thread).  Client sends OPTIONS or
  INVITE with unique `Call-ID: bench-<n>`, server replies `SIP/2.0 200 OK`;
  pipeline window 64, 1000 warmup + 20000 measured requests per run.
  Warmup and measured traffic have a clean boundary (no measured request is
  sent before the r0/start sample); the final CPU sample is after the server
  thread/tport/root are joined and retired.  Throughput uses the final reply
  timestamp.  Latency is request-to-reply time per Call-ID; CPU is total
  process user+sys time for both client and server, not server-only CPU.
  `timeouts` in JSON is the raw client poll-wait counter, not an error.
- Every uring run logs `packet_io: enabled=1 installed=1`,
  `rx_packets=21000`, `tx_submitted=21000 tx_completed=21000`,
  `rx_errors=0 tx_errors=0 arm_errors=0 submit_errors=0 send_queue_full=0`,
  and `fallback: disabled=0 version=0 sigcomp=0 no_port=0 dup=0 arm=0`.
  The benchmark rejects nonzero `tx_errors`, `send_queue_full`, fallback
  counters, or missing RX/TX counts.  Logs are under `bench-data/`.

## Results (4 runs per method/backend, median)

### OPTIONS

| backend | transactions/sec (r1 / r2 / r3 / r4) | median tps | CPU us/request (r1 / r2 / r3 / r4) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 24377.104 / 23950.231 / 24013.150 / 24159.083 | 24086.117 | 70.6972 / 72.4284 / 72.5828 / 71.4646 | 71.9465 | 2653.0 | 2686.0 | 2773.5 |
| epoll/poll | 23940.455 / 24037.624 / 23869.567 / 23897.204 | 23918.830 | 72.7604 / 71.4390 / 71.3488 / 72.3883 | 71.9137 | 2672.0 | 2700.0 | 2818.5 |
| **io_uring delta** | | **+0.70%** | | **+0.05%** | -0.71% | **-0.52%** | **-1.60%** |

Raw logs: `bench-data/options_{uring,epoll}_{1,2,3,4}.log`.

### INVITE

| backend | transactions/sec (r1 / r2 / r3 / r4) | median tps | CPU us/request (r1 / r2 / r3 / r4) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring | 24237.959 / 24045.629 / 24415.642 / 24191.256 | 24214.608 | 70.6419 / 70.6678 / 69.9950 / 70.7485 | 70.6549 | 2639.5 | 2666.5 | 2791.5 |
| epoll/poll | 23978.716 / 24291.154 / 23953.702 / 23874.725 | 23966.209 | 71.4718 / 70.5534 / 72.4986 / 72.7694 | 71.9852 | 2664.5 | 2698.5 | 2819.0 |
| **io_uring delta** | | **+1.04%** | | **-1.85%** | -0.94% | **-1.19%** | **-0.98%** |

Raw logs: `bench-data/invite_{uring,epoll}_{1,2,3,4}.log`.

## Conclusion

For this UDP tport request/reply microbenchmark on the 8-core/16 GiB
constrained 172 host, **these four runs show only small single-digit percent
changes**:

- OPTIONS: +0.70% throughput, CPU +0.05% (no measurable CPU benefit), p99
  -0.52%, p999 -1.60%.
- INVITE: +1.04% throughput, -1.85% CPU/request, p99 -1.19%, p999 -0.98%.

There is no 10x control-plane speedup here; the legacy epoll and io_uring
numbers are close in this microbenchmark.  These figures do not cover TCP,
TLS, full NUA transaction semantics, or an upstream 1.10.12 FreeSWITCH
binary; those need separate benchmarks if required.  Functional/lifecycle
UDP/TCP/TLS results on the same constrained host are in
`STAGE2-8CORE-16G-172-REPORT.md`.

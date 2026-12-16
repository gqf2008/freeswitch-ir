# SIP TCP path optimization: owner-thread submission and stream fast path

Date: 2026-12-16.  Follow-up to `STAGE2-TCP-TLS-PERFORMANCE.md`, which
measured the `uring` TCP stack about 8.5% slower in throughput and 9.4%
higher CPU per request than the legacy epoll/poll control on the same
microbenchmark.  The results below are three-run exploratory medians on a
constrained host without confidence intervals.

## Environment and build

- Host/scope: `172.19.68.217` (`tap-ai-002`, Xeon Gold 6133 2.50 GHz,
  Linux 5.15.0-113-generic), `systemd-run --scope -p AllowedCPUs=0-7
  -p MemoryMax=16G`.
- Baseline tree: `feature/sip-io-uring-packet` at `15a54273f5`; optimized
  working tree adds the changes below.  Source SHA-256:
  - `src/mod/endpoints/mod_sofia/sofia_io_uring_port.c`
    `695e3d9d3545dc4a12193ca0e3b07ca920bb8be68155dd0f14f7004cf7b3af87`
  - `src/mod/endpoints/mod_sofia/sofia_io_uring_tport.c`
    `13583a9c9239232ac432f269db76c7d9c5cacae00ab4c0bcad794615aa6e0bda`
  - `src/mod/endpoints/mod_sofia/test/test_io_uring_tport.c`
    `534332c9b934eb03bdabb321872dd7600ec4a76ab0bf9972e96778be7b163b4d`
  - benchmark source `src/mod/endpoints/mod_sofia/test/sip_io_bench_stream.c`
    `535c8dbab657d45e762cecb77a5cc242bfd86e3d3984aea25a5ff4c871cb3a74`
- Binary: `test/sip_io_bench_stream` SHA-256
  `1723e0f83555622d67be5cdbaa8cc5a0db3c1f63ec067d3295ef2190f56cfeed`.
- sofia-sip 1.13.20 (`libsofia-sip-ua.so.0.6.0` SHA-256
  `287274d9524f32f85e22ca007a67ea1b28a09a35256cbb41139d2310f9aada2a`).
- Modes and workload are unchanged from `STAGE2-TCP-TLS-PERFORMANCE.md`:
  `uring` installs io_uring `su_port` + packet tport; `epoll` sets
  `SU_PORT=epoll` and does not install the shim.  The uring result is the
  combined stack, not the packet transport alone.  1000 warmup + 20000
  measured OPTIONS/INVITE requests, unique Call-IDs, window 64, keyed reply,
  CPU sampled after root destruction.  Every run passed the benchmark's
  callback-error, packet/TLS-counter, exact tx-count and fallback gates
  (`rc=0`).

## Code changes

1. `sofia_io_uring_port.c` - owner-thread direct submission and empty pending
   fast path:
   - record the thread stepping the port (`swu_port_set_owner` in
     `swu_port_wait_events` / `swu_port_step`); submissions and cancels from
     that owner thread between steps use the single-producer SQ ring directly
     instead of allocating a pending-queue request, writing the eventfd wake
     and rearming the wake poll;
   - skip `swu_pending_drain()` mutex work when an atomic `pending_items`
     counter is zero.
   - In the raw benchmark logs, the `su_port async` line changed from
     `pending=20002 wakeups=20001` (baseline) to `pending=0 wakeups=0`
     (optimized) for each TCP/TLS uring run.
2. `sofia_io_uring_tport.c` - stream fast path:
   - allocate `struct sipu_send` and its payload in one block (inline buffer)
     for both `sipu_tport_send` and `sipu_queue_raw_send`, removing one
     allocation/free per send and a separate payload malloc;
   - use `IORING_OP_SEND` / `IORING_OP_RECV` for connected stream sockets
     (`st->stream`) instead of msghdr-based `SENDMSG`/`RECVMSG`; UDP datagram
     paths keep `SENDMSG`/`RECVMSG` because they need the peer address;
   - skip copying the unused sender address in `sipu_recv_done` for streams.
3. `test/test_io_uring_tport.c` - the teardown pending-cancel test now uses a
   fresh io_uring root (no owner thread yet) so its bind receive still goes
   through the su_port pending queue and exercises that cancellation path
   after owner-thread direct submission was added.

## Results (3 runs per protocol/method/backend, median)

### TCP OPTIONS

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring (optimized) | 12927.028 / 12885.444 / 12717.226 | 12885.444 | 77.3645 / 77.5794 / 78.5918 | 77.5794 | 114.0 | 121.0 | 131.0 |
| epoll/poll control | 12939.197 / 12876.915 / 13039.824 | 12939.197 | 77.2150 / 77.5959 / 76.6438 | 77.2150 | 138.0 | 148.0 | 168.0 |
| **io_uring vs epoll** | | **-0.42%** | | **+0.47%** | -17.39% | -18.24% | -22.02% |

| io_uring baseline (previous 3-run median) | baseline median tps | opt median tps | tps change | baseline CPU | opt CPU | CPU change |
|---|---:|---:|---:|---:|---:|---:|
| before -> after | 11652.907 | 12885.444 | **+10.58%** | 85.7613 | 77.5794 | **-9.54%** |

Raw optimized logs: `bench-stream-opt-data/tcp_options_{uring,epoll}_{1,2,3}.log`; baseline: `bench-stream-data/tcp_options_{uring,epoll}_{1,2,3}.log`.

### TCP INVITE

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring (optimized) | 12754.565 / 12821.302 / 12936.201 | 12821.302 | 78.3333 / 77.9342 / 77.2707 | 77.9342 | 115.0 | 124.0 | 145.0 |
| epoll/poll control | 13048.119 / 13032.220 / 13027.754 | 13032.220 | 76.5628 / 76.6611 / 76.7224 | 76.6611 | 138.0 | 149.0 | 167.0 |
| **io_uring vs epoll** | | **-1.62%** | | **+1.66%** | -16.67% | -16.78% | -13.17% |

| io_uring baseline (previous 3-run median) | baseline median tps | opt median tps | tps change | baseline CPU | opt CPU | CPU change |
|---|---:|---:|---:|---:|---:|---:|
| before -> after | 11632.783 | 12821.302 | **+10.22%** | 85.8928 | 77.9342 | **-9.27%** |

Raw optimized logs: `bench-stream-opt-data/tcp_invite_{uring,epoll}_{1,2,3}.log`; baseline: `bench-stream-data/tcp_invite_{uring,epoll}_{1,2,3}.log`.

### TLS OPTIONS

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring (optimized) | 10009.083 / 9915.549 / 10033.381 | 10009.083 | 99.8498 / 100.7925 / 99.6111 | 99.8498 | 148.0 | 157.0 | 188.0 |
| epoll/poll control | 7683.035 / 7648.096 / 7526.003 | 7648.096 | 130.0402 / 130.7279 / 132.8445 | 130.7279 | 8343.0 | 10505.0 | 11937.0 |
| **io_uring vs epoll** | | **+30.87%** | | **-23.62%** | -98.23% | -98.51% | -98.43% |

| io_uring baseline (previous 3-run median) | baseline median tps | opt median tps | tps change | baseline CPU | opt CPU | CPU change |
|---|---:|---:|---:|---:|---:|---:|
| before -> after | 9207.806 | 10009.083 | **+8.70%** | 108.5024 | 99.8498 | **-7.97%** |

Raw optimized logs: `bench-stream-opt-data/tls_options_{uring,epoll}_{1,2,3}.log`; baseline: `bench-stream-data/tls_options_{uring,epoll}_{1,2,3}.log`.

### TLS INVITE

| backend | transactions/sec (r1 / r2 / r3) | median tps | CPU us/request (r1 / r2 / r3) | median CPU | median p50 us | median p99 us | median p999 us |
|---|---|---:|---|---:|---:|---:|---:|
| io_uring (optimized) | 9966.413 / 8697.482 / 9837.809 | 9837.809 | 100.3570 / 114.9464 / 101.6708 | 101.6708 | 149.0 | 161.0 | 224.0 |
| epoll/poll control | 7665.443 / 7640.082 / 7557.462 | 7640.082 | 130.3778 / 130.7736 / 132.2511 | 130.7736 | 8369.0 | 8633.0 | 8994.0 |
| **io_uring vs epoll** | | **+28.77%** | | **-22.25%** | -98.22% | -98.14% | -97.51% |

| io_uring baseline (previous 3-run median) | baseline median tps | opt median tps | tps change | baseline CPU | opt CPU | CPU change |
|---|---:|---:|---:|---:|---:|---:|
| before -> after | 9241.542 | 9837.809 | **+6.45%** | 108.1520 | 101.6708 | **-5.99%** |

Raw optimized logs: `bench-stream-opt-data/tls_invite_{uring,epoll}_{1,2,3}.log`; baseline: `bench-stream-data/tls_invite_{uring,epoll}_{1,2,3}.log`.

## Validation

- `./test/test_io_uring_tls`: `PASS tls io_uring smoke`, exit 0 (its
  `fallback_activate=1/errors=3` counters are from intentional injection
  subtests).
- `./test/test_io_uring_tport` (packet mode): `PASS tport io_uring smoke`,
  exit 0; `cancel_pending=1 cancel_sqe=108 pending=7 wakeups=7`.
- `TEST_IO_URING_TPORT_BIN=./test/test_io_uring_tport sh
  test/test_io_uring_tport_modes.sh`: all 6 modes PASS, exit 0.
- `./test/sip_io_bench uring OPTIONS 20000 64`: completed 20000 requests
  (UDP smoke check).

## Conclusion

- **TCP**: optimized io_uring is +10.58% / +10.22% throughput and
  -9.54% / -9.27% CPU per request versus the previous io_uring
  baseline (OPTIONS / INVITE).  Against the epoll control in the same run it
  is -0.42% / -1.62% throughput and +0.47% /
  +1.66% CPU per request, but median p99 is about 17% lower and median
  p999 is 13-22% lower.
- **TLS**: optimized io_uring is +8.70% / +6.45% throughput and
  -7.97% / -5.99% CPU per request versus the previous baseline;
  against epoll it is +30.87% / +28.77% throughput, -23.62% /
  -22.25% CPU, and p99/p999 about 98% lower.
- These are exploratory 3-run point estimates on a constrained host.  The
  TLS INVITE io_uring round 2 log (`tls_invite_uring_2.log`, 8697.482 tps,
  114.9464 CPU us/request) is slower than rounds 1 and 3 and is retained in
  the median.  No 10x control-plane speedup is claimed.

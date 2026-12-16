# Stage 1 io_uring vs official traditional-poll path comparison (172 host)

Date: 2026-12-16.  Source: branch `feature/sip-io-uring-packet` at
`9ba6b3de4ce744bd466409ab4ff701e4f9a8715e`; `libfreeswitch.so` SHA-256
`439cf96f7ba13ccc6be1e4f54c328e39c419a32c272be22ba00034b76c393a4e`,
harness binary SHA-256
`78bac0a3770a1788aeb35195657619a9fa5763aa060baa50f5210ca669634ed0`
(172 clone, gcc 11.4.0, `-O3 -g -march=native -mtune=native
-Wno-error=array-bounds`; harness built `CC="cc -O2"` from branch source with
the temporary peer-affinity patch retained in the 8c16g report, env unset
here so all processes ran unconstrained).

## Baseline (official traditional poll path)

The official/legacy baseline is the Stage 0 `proxy_media` traditional
session-thread `poll()` RTP path at commit `831329c032` measured on the same
172 host (80-logical-CPU / 40-physical-core Xeon Gold 6133 2.5 GHz, Linux
5.15, host loadavg 11.77-15.82 in the cited pair; the wider Stage 0 matrix
loadavg was ~9-16; no CPU/memory cap) in
`stage0-data-linux/calls2000-proxy-ticking.json` and
`calls5000-proxy-ticking.json`:

| tier | traditional-poll baseline (us/rx-pkt) | cores |
|---|---:|---:|
| 2000 calls | 77.0761 | 15.425493 |
| 5000 calls | 68.4256 | 34.226045 |

## New io_uring runs (same 172 host, unconstrained, same lane configs as VM)

Direct harness runs (`--mode proxy --timer ticking --rtcp off --pps 50
--seconds 2 --warmup 3 --idle 1`, 4/10 peer workers for 2000/5000),
configs `conf-stage1-2-uring` (2000) and `conf-stage1-4-uring` (5000);
artifacts under `stage1-data/official-compare/`.  The cited Stage 0 baseline
JSONs used the same 2 s measurement, 4/10 peer workers and call tiers, but
traditional polling has no lane config, and their `warmup_seconds` was 1
versus 3 here.  All runs: zero drop delta, `oracle.ok=true`
with all error/mismatch counters 0, `path_proof.ok=true`.

| tier | run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 us | loadavg start/end | vs baseline |
|---|---|---:|---:|---:|---|---|---:|
| 2000 | `opt_2000_2lane.json` | 6.7532 | 1.3505 | 199,979 | 512 / 1024 / 2048 | 17.79 / 15.86 | **11.41x** |
| 5000 | `opt_5000_4lane_1.json` | 6.6047 | 3.3023 | 499,998 | 512 / 2048 / 8192 | 4.67 / 5.82 | **10.36x** |
| 5000 | `opt_5000_4lane_2.json` | 6.3943 | 3.1970 | 499,978 | 512 / 4096 / 8192 | 4.09 / 4.99 | **10.70x** |
| 5000 | `opt_5000_4lane_3.json` | 6.4508 | 3.2255 | 500,017 | 512 / 16384 / 16384 | 4.99 / 5.16 | **10.61x** |
| 5000 | `opt_5000_4lane_4.json` | 8.1200 | 4.0601 | 500,017 | 131072 / 524288 / 524288 | 5.16 / 7.03 | 8.43x |
| **5000 median (4)** | | **6.5278** | 3.2639 | 500,007 | | | **10.48x** |

The fourth 5000-call run is a latency outlier (p50 ~131 ms, 4.06 cores,
`lat_clipped_over_1s=143028`; all other runs 0) despite passing
loss/oracle/path checks; excluding it gives median 6.4508 us (10.61x).  The
median including it is 6.5278 us (10.48x).

## Conclusion and caveats

Against the official traditional-poll baseline on the same 172 host with
unconstrained CPU/memory (io_uring side using the same 2-lane/4-lane configs
as the VM; baseline has no lane config and is matched by call tier and peer
workers), the io_uring implementation is **11.41x at 2000 calls** and
**10.48x at 5000 calls** (4-run median), crossing the 10x target at both
tiers.  These are
non-interleaved single-host comparison runs under host loadavg 4-18, not a
formal 5-round load-gated acceptance; the official baseline data was
collected earlier in Stage 0 under loadavg 9-16.  The 8-core/16-GiB
cgroup-constrained runs in `STAGE1-8CORE-16G-172-REPORT.md` remain slower at
5000 calls (8.67x) and are not superseded by this unconstrained comparison.

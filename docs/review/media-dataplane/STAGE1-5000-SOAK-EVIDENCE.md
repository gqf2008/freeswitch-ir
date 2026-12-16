# Stage 1 5000-call soak evidence (unconstrained 172 host)

Date: 2026-12-16.  Source: branch `feature/sip-io-uring-packet` at
`9ba6b3de4ce744bd466409ab4ff701e4f9a8715e`; build identity as in
`STAGE1-OFFICIAL-POLL-COMPARISON.md` (`libfreeswitch.so` SHA-256
`439cf96f7ba13ccc6be1e4f54c328e39c419a32c272be22ba00034b76c393a4e`,
harness binary SHA-256
`78bac0a3770a1788aeb35195657619a9fa5763aa060baa50f5210ca669634ed0`).
Runs were unconstrained on `172.19.68.217` (`tap-ai-002`, 80 logical CPUs
Xeon Gold 6133 2.50 GHz, Linux 5.15.0-113-generic) with
`--calls 5000 --mode proxy --timer ticking --rtcp off --pps 50 --warmup 3
--idle 1 --conf conf-stage1-4-uring` and measurement seconds 30/120/300
(10 peer workers).  No CPU/memory scope; shared host loadavg is reported per
run.

| run | seconds | us/peer-forwarded-pkt | cores | p50 / p99 / p999 us | lat_samples | lat_clipped_over_1s | drops | loadavg start/end |
|---|---:|---:|---:|---|---:|---:|---:|---|
| `stage1-data/soak/soak_5000_4lane_30s.json` | 30 | 6.3723 | 3.1862 | 512 / 8192 / 16384 | 14,979,576 | 0 | 0 | 3.23 / 8.08 |
| `stage1-data/soak/soak_5000_4lane_120s.json` | 120 | 6.3847 | 3.1924 | 512 / 16384 / 16384 | 59,925,574 | 0 | 0 | 8.07 / 12.93 |
| `stage1-data/soak/soak_5000_4lane_300s.json` | 300 | 6.9301 | 3.4650 | 512 / 16384 / 16384 | 149,968,920 | 0 | 0 | 4.89 / 14.84 |

All three runs have `oracle.ok=true` with all error/mismatch counters 0,
`path_proof.ok=true`, zero drop delta (30s: 14,990,131 tx/rx packets; 120s:
59,990,456; 300s: 149,989,878), and `tx_pps_actual` 500,003 / 500,003 /
499,999.  The 300 s run covers ~150 million forwarded packets with zero
latency clipping and p999 16 ms; its higher average CPU (6.9301 us) occurred
while host-wide loadavg rose to 14.84, versus 6.37-6.38 us in the lower-load
30/120 s runs.

An earlier 2-second unconstrained 4-lane run
(`stage1-data/official-compare/opt_5000_4lane_4.json`) showed a latency
outlier: 8.1200 us with p50 ~131 ms and `lat_clipped_over_1s=143028` (one
of four short runs).  It did not recur in the 30/120/300 s soak runs.  These soak runs improve stability evidence but are not a 30-60 minute
soak and do not by themselves guarantee SLA compliance; tail-latency gates
and a longer dedicated-host soak remain required.

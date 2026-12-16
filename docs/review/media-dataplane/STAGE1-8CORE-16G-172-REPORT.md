# Stage 1 media-plane report on 8-core / 16 GiB constrained 172 host

Date: 2026-12-16.  Source: branch `feature/sip-io-uring-packet` at
`9ba6b3de4ce744bd466409ab4ff701e4f9a8715e` (clone on 172), including
`4c0827affc`, `9e71c4e53b`, `b782e5c909` and the reverted
`5190b3d572`/`84cb0eba89` sequence.

## Environment and isolation

- Host: `172.19.68.217` (`tap-ai-002`), Ubuntu 22.04, kernel
  `5.15.0-113-generic`, Intel Xeon Gold 6133 @ 2.50 GHz, 80 logical CPUs
  (2 sockets x 20 cores x 2 threads), 93 GiB RAM.  Host-wide loadavg during
  runs was ~10-14; it is not a dedicated VM.
- Test sandbox: `systemd-run --scope -p AllowedCPUs=0-31 -p MemoryMax=16G`
  (memory.max = 17,179,869,184 bytes = 16 GiB; pids.max = 115,110).
- FreeSWITCH process under test (`fs_stage0` main process and all FS threads):
  pinned with `taskset -c 0-7` -> **8 physical cores on socket 0**.  Peak RSS
  (`rss_peak_kb`) was 1,098,136 KiB ~= 1.047 GiB (2000 calls) and 2,695,412
  KiB ~= 2.571 GiB (5000 calls), below the 16 GiB cap.
- Peer workers are local test clients; they remain inside the same 16 GiB
  memory cgroup and 0-31 cpuset as FS, but are outside the 8-core FS CPU
  budget.  On this older Xeon with 10 peer workers they consume far more CPU
  than on the M4 VM (e.g. 79-81 peer CPU-s on the valid 5000-call runs and
  tune run) and starve FS if confined to the same 8 cores.  They were
  therefore pinned to CPUs 8-31 via a **temporary local harness patch** in the
  172 clone (`FS_PEER_CPU_START=8`, 24 CPUs, not committed to the repo;
  patch retained in `stage1-data/8c16g/harness-peer-affinity.patch`).  Original
  harness source SHA-256 `c68f2b0651f2e80339d8262f02d82d61519dd311687c5303cedc23c6e14f0cba`;
  patched source SHA-256
  `a5cc83b25d35fcc958023e9badd63abe984c46b723f599076870c4473512f317`;
  patched harness binary SHA-256
  `78bac0a3770a1788aeb35195657619a9fa5763aa060baa50f5210ca669634ed0`.
- Library build: autotools gcc 11 with
  `-O3 -g -march=native -mtune=native -Wno-error=array-bounds`, harness
  `CC="cc -O2"`; `libfreeswitch.so` SHA-256
  `439cf96f7ba13ccc6be1e4f54c328e39c419a32c272be22ba00034b76c393a4e`.
- Run arguments: `--mode proxy --timer ticking --rtcp off --pps 50 --seconds 2
  --warmup 3 --idle 1`; configs `conf-stage1-2-uring` (2 lanes),
  `conf-stage1-5-uring` (5 lanes), `conf-stage1-8-uring` (8 lanes).
  This is a cgroup/cpuset-constrained shared host, not a virtualized
  dedicated 8-core 16 GiB machine; the host-wide loadavg gate of
  `run_stage1.py` (`start <= max(2.0, 0.25*cores)`, `end <= max(2.0,
  0.35*cores)`, i.e. 2.0/2.8 for 8 cores) is not applicable to the constrained
  scope.  All runs below have zero loss, `oracle.ok=true` with all
  error/mismatch counters 0, and `path_proof.ok=true`.  Environment/build
  provenance (hashes, CFLAGS, cgroup limits, topology) is retained in
  `stage1-data/8c16g/provenance.txt`.

## Results (direct harness JSON artifacts)

| tier / lanes | artifact | us/peer-forwarded-pkt | cores | idle cores | actual pps | p50 / p99 / p999 us | loadavg start/end |
|---|---|---:|---:|---:|---:|---|---|
| 2000 / 2 lanes | `stage1-data/8c16g/opt_2000_2lane_1.json` | 7.0238 | 1.4048 | 0.0260 | 200,004 | 512 / 1024 / 1024 | 13.88 / 12.41 |
| 2000 / 2 lanes | `stage1-data/8c16g/opt_2000_2lane_2.json` | 6.8176 | 1.3636 | 0.0261 | 200,020 | 512 / 1024 / 1024 | 14.14 / 12.36 |
| **2000 median** | | **6.9207** | 1.3842 | 0.0260 | 200,012 | | |
| 5000 / 5 lanes | `stage1-data/8c16g/opt_5000_5lane_1.json` | 7.9329 | 3.9652 | 0.0630 | 499,846 | 512 / 1024 / 4096 | 11.65 / 11.92 |
| 5000 / 5 lanes | `stage1-data/8c16g/opt_5000_5lane_2.json` | 7.8480 | 3.9233 | 0.0628 | 499,904 | 512 / 1024 / 4096 | 11.53 / 14.14 |
| **5000 median** | | **7.8905** | 3.9442 | 0.0629 | 499,875 | | |

Tuning runs (valid, same constraints):
- 2000 calls / 8 lanes (`opt_2000_8lane_tune.json`): 9.1624 us, cores
  1.8330, latency 512/512/1024; adding lanes beyond 2 adds overhead at this
  tier.
- 5000 calls / 8 lanes (`opt_5000_8lane_tune.json`): 9.8784 us, cores
  4.9392, latency 512/4096/4096; more per-lane heartbeat/ring overhead than
  5 lanes.  Unretained tuning observations of 4-lane runs showed queueing
  latency and inflated stats at this constrained host (no 4-lane artifact is
  retained), so 5 lanes is the selected 5000-call config here.

## Assessment against calibrated thresholds

- 2000 calls: median **6.9207 us** <= calibrated 10x threshold **7.71 us**
  (10.2% below), PASS on this constrained 172 host.
- 5000 calls: median **7.8905 us** > calibrated 10x threshold **6.84 us**
  (15.4% above), **FAIL** the fixed threshold on this 8-core constrained
  2.5 GHz Xeon host.  The same source passes on the local 8-vCPU aarch64 VM
  (3.5142 us in `STAGE1-FOLLOWUP-OPTIMIZATION-EVIDENCE.md`); the Xeon 6133
  is older/slower per core and runs kernel 5.15, where
  `IORING_SETUP_COOP_TASKRUN` is unavailable and falls back.

## Artifacts

Raw direct harness JSONs for all six runs are under
`docs/review/media-dataplane/stage1-data/8c16g/`.  They include `drops`,
`oracle`, `path_proof`, `lat_samples`, `rss_peak_kb` and per-run loadavg.
`stage1-data/8c16g/provenance.txt` records host topology, kernel, commit,
CFLAGS, lib/harness/conf hashes and live cgroup limits;
`stage1-data/8c16g/harness-peer-affinity.patch` records the temporary
peer-pinning patch.

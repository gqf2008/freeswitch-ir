# Stage 1 HEAD optimization evidence (local Linux VM)

Date: 2026-12-16.  Code: `26704b6bf6` (`[Core] Avoid full pair snapshots in
fast coordinator`), which includes `f2500b26cf` (COOP_TASKRUN) and the Stage 1
media-plane integration.  This addendum uses the same local Linux VM, harness,
configs and peer-forwarded-pkt denominator as `STAGE1-10X-ACCEPTANCE.md`; it
does **not** claim a same-host legacy/new 10x ratio.

Build identity (all runs): harness source SHA-256
`c68f2b0651f2e80339d8262f02d82d61519dd311687c5303cedc23c6e14f0cba`, harness
binary SHA-256
`7217c0eb8e24bd87b8ccb4c81b85442784a0b1956548b25548b1164f2af616ab`,
libfreeswitch SHA-256
`d2c0b2b3c2a4582f75775d95c4432a128c7ff3a2871abae1e486b6ec974af38c`, source
SHA-256 `src/switch_media_plane.c`
`d05eb033d42d714f704715f55a1de0dd45f2c8ede5f4d6fb43da09c177c75d17`,
`src/switch_ivr_bridge.c`
`e70c42a36fa00a19862dc7524d54aaeb616294616d021f03adf76575ea58439f`, commit
label `26704b6bf6+dirty` (VM source copy has no `.git`; SHA-256 values pin the
build), core autotools gcc `-O3 -g -march=native -mtune=native`, harness
`cc -O2`; local Ubuntu 24.04 arm64 VM (`lima-siptest`, 8 vCPU, Linux
6.8.0-100-generic).  No shared host used.

All runs used `run_stage1.py` defaults (`--mode proxy --timer ticking
--rtcp off --pps 50 --seconds 2 --warmup 3 --idle 1`) with
`conf-stage1-2-uring` (2000 calls, 2 lanes) or `conf-stage1-4-uring` (5000
calls, 4 lanes).  Valid runs have `valid=true`, `invalid_reasons=[]`, zero
drop delta, zero oracle counters and `path_proof.ok=true`; latency values are
power-of-two bucket lower bounds.

## 2000 calls / 200k pps - 4 valid rounds

| run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---|---|
| `stage1-data/head/head_2000_1.json` | 3.0517 | 0.610 | 199,978 | 128 / 256 / 512 | 0.00 / 0.31 |
| `stage1-data/head/head_2000_2.json` | 3.0090 | 0.602 | 199,964 | 128 / 512 / 512 | 0.31 / 0.61 |
| `stage1-data/head/head_2000_3.json` | 3.1210 | 0.624 | 199,984 | 128 / 512 / 1024 | 0.61 / 0.91 |
| `stage1-data/head/head_2000_4.json` | 3.1635 | 0.633 | 199,973 | 128 / 512 / 512 | 0.91 / 1.01 |
| **median / min-max** | **3.0863** / 3.0090-3.1635 | 0.617 | 199,975 | | |

`head_2000_5.json` (2.9700 us, zero drops) was excluded by the loadavg gate
(`loadavg_end_too_high`, 1.01 -> 13.53) and is retained under
`stage1-data/head/invalid/`.  Median is 13.9% below the `595cf33b67` Stage 1
baseline median 3.5829 us and 2.50x below the calibrated 7.71 us threshold.

## 5000 calls / 500k pps - 3 valid rounds

| run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---|---|
| `stage1-data/head/head_5000_1.json` | 3.6310 | 1.817 | 500,401 | 1024 / 16384 / 16384 | 0.00 / 1.38 |
| `stage1-data/head/head_5000_2.json` | 3.7080 | 1.853 | 499,755 | 1024 / 8192 / 16384 | 1.38 / 2.52 |
| `stage1-data/head/head_5000_3.json` | 3.6021 | 1.802 | 500,221 | 1024 / 8192 / 16384 | 0.00 / 1.00 |
| **median / min-max** | **3.6310** / 3.6021-3.7080 | 1.817 | 500,221 | | |

Median is 8.3% below the `595cf33b67` Stage 1 baseline median 3.9619 us and
1.88x below the calibrated 6.84 us threshold.  `head_5000_4.json` (3.6597 us,
zero drops) was excluded by the loadavg gate (`loadavg_end_too_high`,
1.00 -> 12.71) and is retained under `stage1-data/head/invalid/`.  These
three clean rounds were collected after the coordinator fast path; earlier
COOP-only evidence remains in `STAGE1-COOP-TASKRUN-EVIDENCE.md`.

## Notes

- Earlier 2000/5000 sessions were run under host/VM load spikes; runs failing
  the frozen loadavg gate were excluded and retained under
  `stage1-data/head/invalid/`.
- An io_uring multishot receive prototype (per-leg 2-buffer provided-buffer
  ring) was evaluated locally and measured noise-level CPU differences versus
  the baseline; it was reverted and is not part of this build.  No prototype
  artifacts are retained here and no quantitative claim is made for it.
- Same-host legacy/new 10x ratio acceptance is not covered here.

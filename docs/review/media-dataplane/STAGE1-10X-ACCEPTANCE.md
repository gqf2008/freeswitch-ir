# Stage 1 production-tier 10x threshold evidence (local Linux VM)

Date: 2026-12-16.  Code: `595cf33b67` (`[Core] Make media-plane fast wait
event-driven`) on branch `feature/sip-io-uring-packet`, plus the acceptance
evidence files in this commit (no runtime code changes since 595cf33b67).

## Acceptance basis and caveat

`docs/review/media-dataplane/stage0-linux-report.md` §5 calibrates the 10x
targets from the measured legacy proxy_media baseline on the 80-vCPU Xeon
host:

| tier | legacy proxy_media baseline | calibrated 10x target |
|---|---:|---:|
| 2000 calls (4000 legs, 200k pps) | 77.08 us/rx-pkt | **7.71 us/rx-pkt** |
| 5000 calls (10000 legs, 500k pps) | 68.43 us/rx-pkt | **6.84 us/rx-pkt** |

The table below uses the peer-forwarded-valid denominator
(`cpu_us_per_peer_forwarded_pkt` in the JSON), matching the Stage 0
peer-RX/legacy `cpu_us_per_rx_pkt` denominator.  The frozen increment passes
these fixed calibrated thresholds on the local 8-vCPU aarch64 Linux VM with
large margin.

This is an absolute-threshold comparison against the committed Stage 0
calibration, **not** a same-host legacy/new ratio on this VM.  No same-host
legacy/new interleaved 5-round ratio acceptance is claimed or included in this
evidence; formal same-host ratio acceptance remains separate work.

Build identity (all runs): harness binary SHA-256
`7217c0eb8e24bd87b8ccb4c81b85442784a0b1956548b25548b1164f2af616ab`, source
SHA-256 `c68f2b0651f2e80339d8262f02d82d61519dd311687c5303cedc23c6e14f0cba`,
libfreeswitch SHA-256
`03a83cd1affe5c1797d8dfece53fb6b5c1d0984338c0a49e2a8cb70bef8d2499`, commit
label `9e082b44f7+dirty` (the VM source copy has no `.git`; `run_stage1.py`
used that parent label, while build identity is pinned by the three SHA-256
values); core built locally with autotools (`-O3 -g -march=native
-mtune=native`), harness `cc -O2`; local Ubuntu 24.04 arm64 VM
(`lima-siptest`, 8 vCPU, Linux 6.8.0-100-generic).  No shared host used.

## Valid runs and medians

All listed JSONs were produced with `run_stage1.py` defaults (2 s measure, 3 s
warmup, 1 s idle, 50 pps/leg, `--mode proxy --timer ticking --rtcp off`) and
pass `validate_runs.py`, the `run_stage1.py` valid gate (`valid=true`,
`invalid_reasons=[]`, zero loss, pps deviation <=1%, path proof and oracle ok).
Latency values are power-of-two histogram bucket lower bounds in microseconds
(actual latency is in `[bucket, 2*bucket)`), not exact percentiles.

### 2000 calls / 200k pps (2 lanes, io_uring) - 5 valid runs

| run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---|---|
| `stage1-data/acceptance/acc_2000_1.json` | 3.4051 | 0.681 | 199,966 | 512 / 2048 / 4096 | 0.00 / 0.31 |
| `stage1-data/acceptance/acc_2000_2.json` | 3.5829 | 0.716 | 199,966 | 128 / 512 / 512 | 0.39 / 0.56 |
| `stage1-data/acceptance/acc_2000_3.json` | 3.6943 | 0.739 | 199,916 | 128 / 512 / 1024 | 0.58 / 0.72 |
| `stage1-data/acceptance/acc_2000_4.json` | 3.5948 | 0.719 | 200,028 | 128 / 512 / 512 | 0.71 / 0.75 |
| `stage1-data/acceptance/acc_2000_5.json` | 3.5178 | 0.703 | 199,952 | 128 / 1024 / 1024 | 0.79 / 1.43 |
| **median / min-max** | **3.5829** / 3.4051-3.6943 | 0.716 | 199,966 | | |

Target check: median **3.5829 <= 7.71 us** (2.15x below threshold).

### 5000 calls / 500k pps (4 lanes, io_uring) - 5 valid runs

| run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---|---|
| `stage1-data/final_5000_off.json` | 3.9479 | 1.972 | 499,618 | 2048 / 16384 / 16384 | 0.40 / 1.59 |
| `stage1-data/acceptance/acc_5000_1.json` | 3.9619 | 1.982 | 500,187 | 2048 / 8192 / 16384 | 1.16 / 2.07 |
| `stage1-data/acceptance/acc_5000_2.json` | 4.0828 | 2.044 | 500,756 | 2048 / 32768 / 32768 | 1.77 / 1.91 |
| `stage1-data/acceptance/acc_5000_3.json` | 3.8480 | 1.923 | 499,851 | 2048 / 8192 / 16384 | 1.72 / 2.54 |
| `stage1-data/acceptance/acc_5000_8.json` | 3.9722 | 1.985 | 499,642 | 2048 / 8192 / 16384 | 1.51 / 2.53 |
| **median / min-max** | **3.9619** / 3.8480-4.0828 | 1.982 | 499,851 | | |

Target check: median **3.9619 <= 6.84 us** (1.73x below threshold).

### Invalid 5000-call attempts (excluded)

Four earlier 5000-call attempts (`acc_5000_4..7`) are excluded by the loadavg
gate (`invalid_reasons=["loadavg_start_too_high","loadavg_end_too_high"]`).
Their JSON/log artifacts are retained under
`stage1-data/acceptance/invalid/`; all four still show zero drop delta
(990,069 / 989,883 / 991,478 / 988,885 peer packets) and are not used in the
medians above.

## Supporting functional regression

The uring/epoll x RTCP off/on `--verify-control` matrix (including deferred
address/RTCP/UDPTL mutations, same-endpoint RTCP refresh, RTCP event/overflow,
side-B responder, media_timeout and stale-stats guard) all PASS on the same
build: `stage1-data/verify-control-*.txt`.  See
`STAGE1-EVENT-WAKE-EVIDENCE.md` for the functional evidence and lock/ownership
review record.

## Open items

- Same-host legacy/new ratio acceptance is not covered here: these runs
  compare against the fixed Stage 0 calibrated thresholds, and no same-host
  legacy/new interleaved 5-round ratio is claimed.
- 2000/5000 repetitions were taken serially on the local VM.

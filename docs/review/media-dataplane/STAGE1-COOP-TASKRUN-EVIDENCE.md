# Stage 1 io_uring COOP_TASKRUN optimization evidence (local Linux VM)

Date: 2026-12-16.  Code: `f2500b26cf` (`[Core] Use cooperative task_work for
io_uring lanes`).  This is an optimization addendum to
`STAGE1-10X-ACCEPTANCE.md`; it uses the same local Linux VM, harness, configs
and peer-forwarded-pkt denominator.  It is **not** a same-host legacy/new
10x-ratio acceptance run and does not replace the caveats in that report.

Build identity (all runs): harness source SHA-256
`c68f2b0651f2e80339d8262f02d82d61519dd311687c5303cedc23c6e14f0cba`, harness
binary SHA-256
`7217c0eb8e24bd87b8ccb4c81b85442784a0b1956548b25548b1164f2af616ab`,
libfreeswitch SHA-256
`2131543af3f2e3dd234cb77a392ac388791db5baafb4ffafaeefa18cb3828967`, source
`src/switch_media_plane.c` SHA-256
`7ebe3fb67b13703d7ec8cbaedd0228614842255eb4d78877fdac3c07859b2c75`, commit
label `f2500b26cf+dirty` (the VM source copy has no `.git`; the SHA-256
values pin the exact build), core autotools gcc `-O3 -g -march=native
-mtune=native`, harness `cc -O2`; local Ubuntu 24.04 arm64 VM
(`lima-siptest`, 8 vCPU, Linux 6.8.0-100-generic).  No shared host used.

All runs used `run_stage1.py` defaults: `--mode proxy --timer ticking
--rtcp off --pps 50 --seconds 2 --warmup 3 --idle 1`, with
`conf-stage1-2-uring` (2000 calls, 2 lanes) and `conf-stage1-4-uring`
(5000 calls, 4 lanes).  Every valid JSON passes `validate_runs.py`,
`valid=true`, `invalid_reasons=[]`, zero drop delta, zero oracle counters,
and `path_proof.ok=true`; latency values are power-of-two bucket lower bounds.

## 2000 calls / 200k pps - 5 valid rounds

| run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---|---|
| `stage1-data/coop/coopfinal_2000_1.json` | 3.1909 | 0.638 | 200,013 | 128 / 512 / 1024 | 0.00 / 0.66 |
| `stage1-data/coop/coopfinal_2000_2.json` | 3.1223 | 0.625 | 200,046 | 128 / 512 / 512 | 0.66 / 1.04 |
| `stage1-data/coop/coopfinal_2000_3.json` | 3.1184 | 0.624 | 200,008 | 128 / 512 / 512 | 1.04 / 1.26 |
| `stage1-data/coop/coopfinal_2000_4.json` | 3.1763 | 0.635 | 200,070 | 128 / 512 / 512 | 1.26 / 1.29 |
| `stage1-data/coop/coopfinal_2000_5.json` | 3.1962 | 0.639 | 199,801 | 128 / 512 / 1024 | 1.29 / 1.57 |
| **median / min-max** | **3.1763** / 3.1184-3.1962 | 0.635 | 200,013 | | |

Median is 11.3% below the `595cf33b67` Stage 1 median 3.5829 us in
`STAGE1-10X-ACCEPTANCE.md`, and 2.43x below the calibrated 7.71 us threshold.

## 5000 calls / 500k pps - valid rounds

| run | us/peer-forwarded-pkt | cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---|---|
| `stage1-data/coop/coopfinal_5000_6.json` | 3.6936 | 1.843 | 499,040 | 2048 / 16384 / 16384 | 2.00 / 2.76 |
| `stage1-data/coop/coopfinal_5000_7.json` | 3.6728 | 1.835 | 499,670 | 1024 / 8192 / 16384 | 0.02 / 1.65 |
| `stage1-data/coop/coopfinal_5000_8.json` | 3.7087 | 1.852 | 499,430 | 1024 / 8192 / 8192 | 1.59 / 2.74 |
| **median / min-max** | **3.6936** / 3.6728-3.7087 | 1.843 | 499,430 | | |

Median is 6.8% below the `595cf33b67` Stage 1 median 3.9619 us in
`STAGE1-10X-ACCEPTANCE.md`, and 1.85x below the calibrated 6.84 us threshold.
All other 5000-call attempts in this batch (`coopfinal_5000_1..5` and
`9..15`) were excluded by the frozen loadavg gate (their logs/JSON are
retained under `stage1-data/coop/invalid/`); they had zero peer drop delta
(one attempt also had `path_proof_not_ok` from a missing lane pair) and are
not used in the median.  Three valid rounds are reported here because
loadavg-end spikes from the 10,000-session teardown repeatedly failed the
gate during this collection; this addendum is not a formal 5-round
acceptance run.

## Functional checks

`fs_stage0 --verify-control` passed on this exact build (`libfreeswitch`
`2131543a...`, harness `7217c0eb...`) for uring/epoll x RTCP off/on, with
command, config hash, build hashes and exit status recorded in:
`stage1-data/coop/verify-control-uring-rtcp-off.txt` (29 ok),
`verify-control-uring-rtcp-on.txt` (30 ok),
`verify-control-epoll-rtcp-off.txt` (27 ok), and
`verify-control-epoll-rtcp-on.txt` (28 ok); all exit_code 0 and
`PASS stage1 control wake verification`.

The EINVAL first-setup fallback was separately exercised with the syscall
wrapper source `stage1-data/coop/failfirst.c` (SHA-256
`6a046e0fbe7f3afcbf77ea77611a95ae713a16d2f6722fb2c85eb5c2599c39d8`, compiled
`-shared -fPIC -O2 -ldl`), which fails the first `__NR_io_uring_setup` with
`EINVAL`; `stage1-data/coop/verify-control-uring-einval-fallback.txt` records
the command, preload source hash, 29 ok checks, PASS, and exit_code 0.

## Open items

- Same-host legacy/new 10x ratio acceptance is still not covered; these runs
  are absolute calibrated-threshold evidence and an optimization comparison.
- Local-VM 5000 rounds are sensitive to loadavg spikes from session/thread
  setup and teardown; only runs passing the frozen loadavg gate are included.

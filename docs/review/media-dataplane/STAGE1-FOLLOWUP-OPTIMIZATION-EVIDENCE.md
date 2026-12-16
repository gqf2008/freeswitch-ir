# Stage 1 follow-up optimization evidence (local Linux VM)

Date: 2026-12-16.  Code: commits `4c0827affc` (publish uring snapshots only
for dirty legs), `9e71c4e53b` (avoid pair locks in coordinator steady state),
and `b782e5c909` (lock-free coordinator channel exit flags).  These commits
replace the reverted `84cb0eba89` on-demand snapshot attempt (reverted by
`5190b3d572`).  This addendum uses the same local Linux VM, harness source,
configs and peer-forwarded-pkt denominator as `STAGE1-10X-ACCEPTANCE.md`;
the VM binaries were rebuilt for this revision (harness binary and
libfreeswitch hashes differ from the acceptance binaries).  It does **not**
claim a same-host legacy/new 10x ratio.

Build identity for the `b782e5c909` runs and verification logs below:
harness source SHA-256
`c68f2b0651f2e80339d8262f02d82d61519dd311687c5303cedc23c6e14f0cba`, harness
binary SHA-256
`bb516c174712cb639b9076b4f3dd4b9284bf2310fe590446802aa587ab052290`,
libfreeswitch SHA-256
`221f3f7e35977d06682168ca9b6b83c09f2dd9202a8c870ce2d4dae157b8145d`;
recorded `cflags` field: `libfreeswitch autotools gcc -O3 -march=native;
harness cc -O2` (`run_stage1.py --cflags` label).  Source SHA-256 at
`b782e5c909`: `src/switch_media_plane.c`
`92ab69c4f3e2ea108d77d9e47cc834484294c4832564e56b095c316740ce6590`,
`src/switch_ivr_bridge.c`
`8e97c6b231a658d7d83ddb3edbf7418a3a041b8e7e22fb30f11ed9a9c1053e8c`,
`src/switch_channel.c`
`910b24363e1e80be1d3fb84a24feb62cd44f78b8d141ec3bf9f55a8682fda0ee`
(VM source copy has no `.git`, so run metadata reports `commit=unknown`; the
hashes pin the build, and the `commit: b782e5c909` header in the retained
verification logs is a recorded label inferred from those hashes, not git
metadata).  Local Ubuntu 24.04 arm64 VM (`lima-siptest`, 8 vCPU,
Linux 6.8.0-100-generic).  No shared host used.

All runs used `run_stage1.py` with `--mode proxy --timer ticking --rtcp off
--pps 50 --seconds 2 --warmup 3 --idle 1` and `conf-stage1-4-uring` (5000
calls, 4 lanes) or `conf-stage1-2-uring` (2000 calls, 2 lanes).  Valid runs
have `valid=true`, `invalid_reasons=[]`, zero drop delta, `oracle.ok=true`
with zero oracle error/mismatch counters, and `path_proof.ok=true`; latency
values are power-of-two bucket lower bounds.

## Valid wrapped runs (`b782e5c909`)

| run (artifact) | us/peer-forwarded-pkt | cores | idle cores | actual pps | p50 / p99 / p999 bucket lower bounds us | loadavg start/end |
|---|---:|---:|---:|---:|---|---|
| `opt5000_3` (`stage1-data/opt/opt_5000_3.json`) | 3.5142 | 1.7569 | 0.0428 | 499,949 | 1024 / 8192 / 16384 | 0.91 / 1.88 |
| `opt2000_2` (`stage1-data/opt/opt_2000_2.json`) | 2.7595 | 0.5519 | 0.0152 | 200,012 | 128 / 512 / 1024 | 1.81 / 2.01 |

One valid wrapped round per tier is recorded here.  The values are below
the calibrated Stage 1 thresholds (7.71 us at 2000 calls, 6.84 us at 5000
calls).  They are also numerically below the `26704b6bf6` evidence medians
(3.0863 us / 3.6310 us), but these are single non-interleaved rounds under
different loadavg; no improvement or regression conclusion versus HEAD is
claimed from that comparison.

## Verification logs (`b782e5c909` build)

- `stage1-data/opt/verify-control-uring-rtcp-off.txt`: PASS, exit 0.
- `stage1-data/opt/verify-control-epoll-rtcp-off.txt`: PASS, exit 0.
- `stage1-data/opt/smp_core_test.txt`: `smp_core_test PASS`, exit 0.

The verify-control logs record both the libfreeswitch and harness binary
hashes above; `smp_core_test.txt` records the libfreeswitch hash.

## Excluded / intermediate runs

- `stage1-data/opt/invalid/opt_5000_invalid_loadavg.json` (3.4808 us,
  zero drops) was excluded by the loadavg gate (`loadavg_end_too_high`,
  1.76 -> 2.86) and retained under `invalid/`.
- `stage1-data/opt/opt_5000_preb782.json` (run `opt5000_2`, 3.6521 us,
  valid, 1.33 -> 2.51) was collected on `9e71c4e53b` before `b782e5c909`;
  its distinct build identity was libfreeswitch
  `3cc15d51458e42e22c99f275bd7e1c585b6c1f9a8ad0c3cb373419a842ae4c21`,
  harness binary
  `c15da086cf6e02579c02a984822b77853cdb713d54226cf583192ea60e7e75f3`
  (source tree precedes the `b782e5c909` channel-flag change).  Retained
  for history only.

## Notes

- `4c0827affc` publishes only legs whose snapshot-relevant state changed in
  the uring heartbeat; `9e71c4e53b` and `b782e5c909` remove per-tick pair
  locking and per-flag channel mutex locks from the coordinator steady-state
  scan.  Commit messages record unit-test and verify-control results.
- An unrecorded local AF_XDP loopback probe on this VM was rejected by the
  kernel (`getsockopt(XDP_RX_RING)` returned `EOPNOTSUPP`); no probe artifact
  is retained and no AF_XDP backend is claimed or included.  Same-host
  legacy/new 10x ratio acceptance remains separate work.  Earlier wrapping
  attempts before `opt5000_2`/`opt2000_2` are not retained as artifacts.

# Stage 1 media-plane event-driven wake, live stats and control regression record

Date: 2026-12-16.  Branch: `feature/sip-io-uring-packet`; results were captured
from the working tree based on commit `9e082b44f7` and are labelled
`9e082b44f7+dirty` in the JSON records.  Independent review is required by the
project workflow before commit/push.  Local builds and runs only: macOS host's
local Ubuntu 24.04 arm64 VM
(`lima-siptest`, 8 vCPU / Linux 6.8.0-100-generic / 6 GiB).  No remote build
host, 172 farm or shared storage was used.

Build provenance recorded in every result JSON: core is an autotools build
(`make -j6 core`, `CFLAGS="-O3 -g -march=native -mtune=native"`), harness is
`fs_stage0.c` compiled with `CC="cc -O2"` through `build_stage0.sh` and linked
against the local `.libs/libfreeswitch.so`.  The VM source copy has no `.git`,
so `STAGE1_COMMIT=9e082b44f7` produces the explicit dirty label
`9e082b44f7+dirty`; executed harness binary SHA-256
`7217c0eb8e24bd87b8ccb4c81b85442784a0b1956548b25548b1164f2af616ab`, source
SHA-256 `c68f2b0651f2e80339d8262f02d82d61519dd311687c5303cedc23c6e14f0cba`,
libfreeswitch SHA-256
`03a83cd1affe5c1797d8dfece53fb6b5c1d0984338c0a49e2a8cb70bef8d2499`.

## Scope of this increment

1. **Event-driven bridge fast wait**
   - Per-session internal wake object (`smp_wake_t`, nonblocking pipe fds with
     `FD_CLOEXEC`, CAS-published in `session->mp_wake`).
     `switch_core_session_wake_session_thread()` signals both the legacy
     condvar and the media-plane wake object while armed.
   - `mp_bridge_fast_wait()` waits on the session wake fd instead of the
     previous 10 ms timed poll.  It polls only when a `media_timeout` deadline
     exists, the leg snapshot is not yet valid, the coordinator is unavailable
     or the wake object is absent.
   - Nonzero session control queues (message/indication, signal data, event,
     private event) and nonzero RTP pending bits (break, kill, deferred RTCP
     change, deferred local/remote address update, deferred UDPTL mode) are
     checked before `mp_bridge_should_end()` and force handoff to legacy
     ownership without parsing applications under `mp->mutex` or lane
     ownership.
   - Setup backlog is drained before `LANE_OWNED`; coordinator checks channel
     state/running-state mismatches, end conditions, and pair fault/downgrade
     snapshots and wakes both sessions.  Coordinator tick is configurable
     (`rtp-dataplane-coordinator-tick-ms`, validated 10..500 ms, default 50).

2. **Live stats and deferred RTP/RTCP mutations**
   - RTP sessions bind their lane leg handle while `LANE_OWNED`;
     `switch_rtp_get_stats()` syncs delta packet/byte/RTCP stats from the leg
     snapshot under `flag_mutex`.  Snapshots carry separate monotonic
     `publish_seq` and `rtcp_publish_seq` values exported from the leg and RTCP
     seqlocks; stale leg snapshots cannot regress the delta baseline and RTCP
     updates are tracked independently (including RTCP-only epoll ticks and
     final import).  Handles are cleared before pair removal.
   - `switch_rtp_activate_rtcp()` in a non-owned state defers parameters,
     sets `PENDING_RTCP_CHANGE`, wakes the session, and applies activation
     when ownership returns to `SESSION_OWNED`; the owned helper validates the
     MUX remote address before touching sockets, handles RTCP-MUX on/off
     transitions idempotently, closes old separate RTCP sockets only after
     replacement state is ready, rebuilds the RTCP pollset, and logs deferred
     activation failures instead of silently discarding them.
   - `switch_rtp_set_local_address()`, `switch_rtp_set_remote_address()`,
     `switch_rtp_udptl_mode()` and `switch_rtp_activate_rtcp()` serialize on
     the canonical existing lock order (`read_mutex` -> `write_mutex` ->
     `flag_mutex`, with remote-address taking `write_mutex` only) and hold
     `flag_mutex` through the owned socket mutation so flag-only paths
     (`destroy`/`kill_socket`/`break`/`get_stats`) cannot race it.  While
     non-owned they defer the mutation with a pending bit and wake the session;
     `set_state(SESSION_OWNED)` and `export_and_wait()` acquire the same
     locks so deferred operations are applied in request sequence order and
     cannot be overtaken or race a handshake.  Local-address replace rebuilds
     the dedicated RTCP socket even for a same-endpoint refresh (the old
     sockets were shut down), keeps RTP output aliases and re-establishes RTCP
     output; repeated deferrals reuse fixed host buffers.
   - `switch_rtp_break()`, `switch_rtp_kill_socket()`,
     `switch_rtp_set_media_timeout()` and private/event queue wake paths signal
     the session media-plane wake.
   - Lane error/downgrade/RTCP-overflow paths publish the pair snapshot before
     signaling the leg wake, so a woken session always observes the reason.
   - `switch_rtp_export_and_wait()` makes export + `WAIT_CONTROL` atomic under
     `flag_mutex`; failed handshake restores both legs to `SESSION_OWNED`.

3. **Active-leg publish list (defect found by the live-stats regression)**
   - The io_uring heartbeat previously scanned a 32768-slot table with a
     256-slots-per-10 ms cursor, taking up to ~1.28 s to revisit a leg, so
     newly added pairs could be invisible to snapshot readers.
   - Each lane now keeps a compact mutex-protected `active_legs` list,
     updated on pair add and on epoll/uring finalize/reap paths.  The
     heartbeat snapshots every active leg and retries pending uring arms in
     128-leg chunks (still iterating only the owning lane thread's view).

## Harness regression subset (`fs_stage0 --verify-control`)

Dedicated verification configs are added with the same dataplane backend as
the benchmark configs, plus deterministic test timing:
`tools/media-plane-bench/conf-stage1-verify-uring` and
`.../conf-stage1-verify-epoll` set
`rtp-dataplane-coordinator-tick-ms=500`, `rtp-dataplane-heartbeat-ms=1` and
`rtp-dataplane-rtcp-ring=1`.  The 500 ms coordinator tick lets the test first
observe a coordinator-fallback handoff, then run all direct-wake cases inside a
400 ms window (`DIRECT_WINDOW_MS`) before the next coordinator pass; any
failure of the direct media-plane wake path therefore fails the test instead
of passing via coordinator fallback.  `--verify-control` requires
`--calls >= 22` and exits non-zero on failure.  It prints PASS/FAIL and does
not write a JSON record (the `--json` option is not used).

Example commands (run from the VM source root):

    ./tools/media-plane-bench/fs_stage0 --calls 22 --mode proxy --timer ticking \
      --seconds 1 --warmup 1 --idle 0 --pps 50 --rtcp off \
      --conf tools/media-plane-bench/conf-stage1-verify-uring --verify-control

    ./tools/media-plane-bench/fs_stage0 --calls 22 --mode proxy --timer ticking \
      --seconds 1 --warmup 1 --idle 0 --pps 50 --rtcp on \
      --conf tools/media-plane-bench/conf-stage1-verify-uring --verify-control

The same two commands are also run with `conf-stage1-verify-epoll`.

Covered checks (all PASS in the four saved logs under `stage1-data/`):

- pre-`LANE_OWNED` setup backlog drain: signal data is queued on call 15's
  `session_a` before bridge threads launch, and the initial
  `active_pairs == calls` check proves the handshake did not immediately
  hand off with a pending control item;
- mid-call live stats advance while `LANE_OWNED`;
- stale-stat snapshot regression: after traffic is stopped and drained,
  synthetic snapshots with `publish_seq` newer/older/newer confirm an old
  publication cannot regress the delta baseline and the next new publication
  adds only its one-packet delta;
- RTCP receive event wake (`--rtcp on`): a single injected RTCP RR produces a
  `RECV_RTCP_MESSAGE` event while the pair remains active (event callback bound
  by the harness), proving the lane RTCP event wake reaches bridge processing
  without leaving the lane;
- coordinator fallback (`transfer-coordinator`): `CF_TRANSFER` set on call 11
  without a state-change wake is detected by the coordinator;
- direct-wake cases within the 400 ms window after that coordinator pass:
  hangup A/B, transfer flag+state wake, RTP break (with `CF_TRANSFER` keeping
  the transient `SWITCH_RTP_FLAG_BREAK` observable after handoff), RTP kill
  (`SWITCH_RTP_FLAG_IO` cleared), message/indication queue, private event,
  custom event, signal data, deferred runtime RTCP activation
  (`SWITCH_RTP_FLAG_ENABLE_RTCP` applied; RTCP-off run), deferred remote
  address (polled until owned with `switch_rtp_get_remote_port() == 41001`),
  deferred UDPTL mode (`SWITCH_RTP_FLAG_UDPTL` applied), deferred local
  address (distinct free port; old port bindable/released, new port bound by
  RTP; RTCP-on additionally checks old/new RTCP ports and a same-endpoint
  refresh followed by an injected RTCP event on the rebuilt socket), side-B
  responder pending RTP break and queued indication handoff,
  bad-PT downgrade after three injected wrong-PT packets, fatal socket fault
  after 64 consecutive `ECONNREFUSED` peer-close failures (io_uring only;
  channel hangup observed), and RTCP overflow downgrade after an injected RR
  burst (rtcp-on run, ring cap 1, 512 RRs);
- `media_timeout` 100 ms boundary: hangup cause `MEDIA_TIMEOUT` observed at
  ~106-113 ms observed in the saved logs (the 20 ms stop/drain pause for the
  stale-stats check is inside this interval).

The epoll backend passes the same suite with both RTCP modes except the
fatal-socket-fault check, which is skipped explicitly because its injected
`ECONNREFUSED` path requires the io_uring backend's connected UDP sockets
(epoll relays with unconnected `sendto`).

Caveat: the message/private-event/custom-event/signal-data checks verify that
a nonempty control queue triggers handoff to legacy ownership; they do not
assert application-level consumption/delivery of each queued item after
handoff.  Side-B responder coverage is representative (rtp-break-b and
message-queue-b); the remaining control mutations target side A.  The
setup-backlog check validates pre-`LANE_OWNED` draining overall (the
pre-launch queued item is consumed before `LANE_OWNED`) rather than isolating
the newly added pre-handshake drain call from the earlier loop drain.

## Local VM valid benchmark results

Four fresh runs were made after the review fixes using the repository
`run_stage1.py` wrapper (with the working-tree metadata fixes described above)
and its gate (schema, loadavg, offered vs actual pps
<=1%, loss <=0.2%, latency clipping, path proof and packet oracle).  All four
have `valid=true`, `invalid_reasons=[]`, zero loss, `path_proof.ok=true`,
`oracle.ok=true`, and zero oracle errors.  JSON records are in `stage1-data/`.

| Run | Config | Offered pps | us / FS rx pkt | cores | p50 / p99 / p999 us | RTCP tx/rx |
|---|---|---:|---:|---:|---|---:|
| 500 calls, RTCP off | 2 lanes, io_uring | 50,000 | 3.220 | 0.161 | 128 / 512 / 1024 | 0 / 0 |
| 500 calls, RTCP on | 2 lanes, io_uring | 50,000 | 3.290 | 0.165 | 128 / 256 / 512 | 1000 / 1000 |
| 2000 calls, RTCP off | 2 lanes, io_uring | 200,000 | 3.559 | 0.714 | 128 / 512 / 1024 | 0 / 0 |
| 5000 calls, RTCP off | 4 lanes, io_uring | 500,000 | 3.853 | 1.972 | 2048 / 16384 / 16384 | 0 / 0 |

Paths and loadavg / actual pps:
- `stage1-data/final_500_off.json` (0.06/0.13, 49,951 pps actual)
- `stage1-data/final_500_on.json` (0.13/0.20, 49,981 pps actual)
- `stage1-data/final_2000_off.json` (0.20/0.33, 200,005 pps actual)
- `stage1-data/final_5000_off.json` (0.40/1.59, 499,618 pps actual)
- `stage1-data/verify-control-uring-rtcp-off.txt`
- `stage1-data/verify-control-uring-rtcp-on.txt`
- `stage1-data/verify-control-epoll-rtcp-off.txt`
- `stage1-data/verify-control-epoll-rtcp-on.txt`

The verify logs include UTC timestamp, command line, harness binary/lib/config
SHA-256s, PASS/FAIL lines and exit code.  All four JSONs pass
`tools/media-plane-bench/validate_runs.py`.

## Known caveats / open items

- `--verify-control` validates control-plane handoff and effect assertions;
  it does not replace broader lifecycle/fault fuzzing or the full production
  10x acceptance suite across all frozen tiers.
- Fatal socket-fault injection is meaningful only on the connected-UDP
  io_uring backend; epoll skips it explicitly.
- Deferred address/UDPTL/RTCP mutations return success at request time while
  non-owned; failures during application on downgrade are logged rather than
  returned to the original signaling caller.  Deferred operations retain
  request sequence order per operation type (latest request of each type
  wins); a KILL pending bit suppresses them.
- This record does not itself assert independent review approval; the review
  gate is maintained separately in the project workflow.

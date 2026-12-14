# rtp-pump-bench (M0)

Standalone RTP receive microbenchmark for the RTP I/O pump work. It does not
link against FreeSWITCH and does not read any repo configuration; it only
models the two socket-receive shapes under discussion.

Two models are measured on UDP loopback with one socket per "leg":

| Variant | Shape | What it represents |
|---------|-------|--------------------|
| **A** | one thread per socket, each thread does `poll(2)` then `recv(2)` on its own socket, polling with a 20 ms timeout | today's FreeSWITCH: thread-per-session, softtimer tick wakes every session thread |
| **B** | K poll-lane threads (`kqueue` on macOS, `epoll` on Linux, `poll(2)` fallback) feed a per-socket SPSC ring; one consumer thread per socket blocks on a condition variable until a packet is queued | the future pump: few event threads feed the existing session threads |

The sender is a **separate process** (`--sender`, forked/exec'd by the
receiver) so `getrusage` on the receiver does not include send-side CPU.

## Build

Portable C11 + pthreads:

```sh
cc -O2 -pthread -o bench bench.c
# or
make
```

On this macOS machine the CommandLineTools SDK (27.2) is newer than the
active linker, and a plain `cc` fails with `tbd: unknown architecture
arm64e.x1-macos`. Use the Xcode SDK explicitly:

```sh
SDK=$(xcode-select -p)/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
cc -O2 -pthread -isysroot "$SDK" -o bench bench.c
# or
make CFLAGS="-O2 -pthread -isysroot $SDK"
```

(That failure is an environment/SDK mismatch, not a problem in `bench.c`.)

## Run

```sh
# variant A, 1000 legs, 50 pps per leg, 4 s load, 10 s idle
./bench --variant A --legs 1000 --pps 50 --seconds 4 --idle 10

# variant B with 2 poll lanes
./bench --variant B --lanes 2 --legs 1000 --pps 50 --seconds 4 --idle 10
```

`--legs N` binds `N` UDP sockets on `127.0.0.1:<base-port>..<base-port>+N-1`
(default base 39000). `--base-port` must be free; two runs cannot overlap on
the same range.

Options:

| Option | Default | Meaning |
|--------|---------|---------|
| `--variant A\|B` | A | receiver model |
| `--legs N` | 100 | number of sockets / flows |
| `--lanes K` | 1 | poll lanes for variant B |
| `--pps P` | 50 | packets per second per leg |
| `--seconds S` | 5 | load duration |
| `--idle S` | 0 | idle window after the sender stops |
| `--base-port P` | 39000 | first loopback port |
| `--poll-tick-ms T` | 20 | variant A poll timeout; **0** = block forever (no softtimer tick) |
| `--sender --start-fd FD` | | internal sender mode |

## What the numbers mean

The receiver prints one line:

```
RESULT variant=A legs=1000 lanes=0 pps_target=50 seconds=4.000 load_wall=4.353
       packets=199... recv_pps=49... cpu_s=... utime_s=... stime_s=...
       ctx_vol=0 ctx_invol=... cpu_us_pkt=... seq_gaps=0 out_of_order=0 dup=0
       ring_drops=0 drops=0
       idle_s=10.0 idle_cpu_s=... idle_ctx_vol=0 idle_ctx_invol=...
       frozen=1000/1000
```

| Field | Meaning |
|-------|---------|
| `packets` | datagrams delivered to the socket layer and processed in the measured window |
| `recv_pps` | `packets / seconds`: aggregate receive rate during the sender's active period |
| `cpu_s` | `utime + stime` for the whole receiver process during load, from `getrusage(RUSAGE_SELF)` |
| `utime_s`, `stime_s` | user / system components |
| `cpu_us_pkt` | `cpu_s * 1e6 / packets`, the number to compare between variants |
| `ctx_vol`, `ctx_invol` | `ru_nvcsw` / `ru_nivcsw` deltas for the load window |
| `seq_gaps` | missing packets inferred from per-leg sequence numbers (sender-side loss / UDP drop / receive queue overflow) |
| `out_of_order`, `dup` | late / duplicate sequence numbers |
| `ring_drops` | variant B only: packets dropped because the per-socket SPSC ring was full |
| `drops` | `seq_gaps + ring_drops` |
| `idle_s` | wall time of the idle window (senders stopped, receiver still armed) |
| `idle_cpu_s` | receiver CPU during that idle window |
| `idle_ctx_*` | context switches during the idle window |
| `frozen` | consumers that took their final counter snapshot; must be `legs/legs` |

## Measurement notes and honest caveats

- **Load window includes a 0.35 s drain.** The sender stops after `--seconds`;
  the receiver keeps reading for another 0.35 s to catch packets in flight,
  then stops and joins its threads. `load_wall` reports the real window.
  `recv_pps` divides by `--seconds`, not `load_wall`.
- **Threads are joined before the load snapshot.** Darwin only folds a live
  thread's `ru_nvcsw` into the process totals when the thread exits, while
  CPU time is already live-accounted. Joining before `getrusage` makes the
  context-switch counters complete; the idle phase then starts a fresh set of
  blocked threads and reports CPU live plus context switches after the join.
- **On this Darwin build, blocking waits are reported as involuntary.** A
  thread blocked in `poll`/`kevent`/`cond_wait` increments `ru_nivcsw`, and
  `ru_nvcsw` stays 0. On Linux the split is the usual voluntary/involuntary
  one. The counters are still comparable between variants on one machine.
- **Variant A includes the softtimer tick by default** (`--poll-tick-ms 20`).
  That is what today's FreeSWITCH does: every session thread wakes at least
  every 20 ms even with no traffic. Use `--poll-tick-ms 0` to measure a purely
  packet-driven variant A as a control.
- **Loopback is not a network.** The kernel may coalesce or pace traffic, and
  drops are inferred from sequence gaps rather than from a socket counter.
- **Idle measurements on a laptop are noisy.** Run with the machine otherwise
  idle and treat sub-10 ms differences as noise.
- **Sender throughput.** One sender thread paces all legs. Its `SENDER` line
  reports actual `sent`/`actual_pps`; if that is well below the target, the
  receiver's numbers describe a lower offered load.

## Suggested matrix

```sh
for n in 100 500 1000; do
  ./bench --variant A --legs $n --pps 50 --seconds 4 --idle 10
  ./bench --variant B --lanes 1 --legs $n --pps 50 --seconds 4 --idle 10
  ./bench --variant B --lanes 2 --legs $n --pps 50 --seconds 4 --idle 10
done
```

## Results on this machine (2026-12-14)

MacBook Air, Apple M4 (arm64, 10 cores), macOS Darwin 27.2, Apple clang 21.
Runs: `--pps 50 --seconds 4 --idle 10`, base port 41000, one run per row.
`cpu_us/pkt` = load-window CPU / packets; `cpu_s` is the whole receiver
process; `idle CPU/10s` is receiver CPU while the sender was stopped.

| legs | model | packets | recv_pps | cpu_s | cpu_us/pkt | ctx invol | invol/pkt | idle CPU/10s |
|-----:|-------|--------:|---------:|------:|-----------:|----------:|----------:|-------------:|
| 100  | A (tick 20 ms) | 19562 | 4890 | 0.420 | 21.5 | 25852 | 1.32 | 0.694 |
| 100  | B, K=1 | 19601 | 4900 | 0.411 | 21.0 | 25841 | 1.32 | 0.00006 |
| 100  | B, K=2 | 19545 | 4886 | 0.519 | 26.6 | 35883 | 1.84 | 0.00003 |
| 500  | A (tick 20 ms) | 97639 | 24410 | 2.171 | 22.2 | 129473 | 1.33 | 5.967 |
| 500  | B, K=1 | 97604 | 24401 | 1.774 | 18.2 | 118141 | 1.21 | 0.00012 |
| 500  | B, K=2 | 97667 | 24417 | 2.357 | 24.1 | 186631 | 1.91 | 0.00017 |
| 1000 | A (tick 20 ms) | 196001 | 49000 | 5.429 | 27.7 | 245418 | 1.25 | 15.813 |
| 1000 | B, K=1 | 193807 | 48452 | 3.749 | 19.3 | 204543 | 1.06 | 0.00032 |
| 1000 | B, K=2 | 196277 | 49069 | 6.394 | 32.6 | 233053 | 1.19 | 0.00034 |
| 1000 | A, no tick (control) | 196638 | 49160 | 2.512 | 12.8 | 201196 | 1.02 | 0.00012 |

`seq_gaps`, `out_of_order`, `ring_drops` were **0** in every run, so there is
no measured packet loss on loopback at 50 pps/leg. Voluntary switches read 0
because Darwin books these blocking wakeups as involuntary (see caveats).

Repeat run (4 s load, no idle) for noise: A/K=1000 23.1-27.7 us/pkt,
B/K=1 19.3-20.6, B/K=2 32.5-32.6, B/K=1 N=500 18.2-21.2, A N=500 21.0-22.2.
Treat differences below ~15% as noise.

### Reading the result

- **Idle is the decisive difference.** Today's model (A, softtimer tick) uses
  0.69 / 5.97 / 15.8 CPU-seconds per 10 s at 100 / 500 / 1000 legs -- at 1000
  legs it burns ~1.58 cores with no traffic at all, driven by 1000 x 50 Hz
  wakeups. Variant B is ~0.0003 CPU-seconds: essentially free when idle. A
  no-tick control is also free, confirming the tick is the cost.
- **Under load B (K=1) wins for N >= 500.** At 1000 legs B/K=1 uses about
  19-21 us/pkt vs 23-28 us/pkt for today's A: roughly 15-30% less receiver
  CPU, with ~1.05 vs ~1.25 context switches per packet. At 100 legs the two
  are indistinguishable (~21 us/pkt).
- **More lanes is not better at this rate.** K=2 is consistently slower
  (24-33 us/pkt) with ~1.2-1.9 switches/pkt: two poll lanes double the
  kevent wakeup/handoff traffic and add cache/scheduler cost without raising
  throughput. K=1 is the best configuration measured.
- **The ring itself costs CPU.** The A no-tick control (12.8 us/pkt) is the
  cheapest per packet, so B's per-packet ring copy + mutex + condition
  variable costs ~6-8 us/pkt. B only beats today's A because A's softtimer
  tick adds an extra wakeup per packet window; in pure relay mode (M3) B's
  cost should be compared against the no-tick control, not against today's
  ticking model.

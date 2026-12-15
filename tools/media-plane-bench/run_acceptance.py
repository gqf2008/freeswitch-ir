#!/usr/bin/env python3
"""Run interleaved legacy/new Stage 1 5000-call acceptance repetitions.

Each valid run is produced by run_stage1.py (schema v1 + valid gate).  Runs
alternate order per repetition to reduce warm/cold bias.  Stops after 5 valid
runs per side (or --max-attempts) and writes a summary with median/min/max/IQR
and 95% CI using the Student-t table from redesign v4.2.
"""
import argparse
import json
import math
import statistics
import subprocess
import sys
import time


T_TABLE = {1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571, 6: 2.447, 7: 2.365, 8: 2.306, 9: 2.262}


def stats(xs):
    n = len(xs)
    s = sorted(xs)
    med = statistics.median(s)
    q1 = statistics.median(s[: (n + 1) // 2])
    q3 = statistics.median(s[(n // 2):])
    iqr = q3 - q1
    mean = statistics.mean(s)
    sd = statistics.stdev(s) if n > 1 else 0.0
    t = T_TABLE.get(n - 1, 1.96)
    ci = t * sd / math.sqrt(n) if n else 0.0
    return {"n": n, "min": s[0], "max": s[-1], "median": med, "mean": mean,
            "q1": q1, "q3": q3, "iqr": iqr, "iqr_over_median": (iqr / med) if med else 0.0,
            "ci95_halfwidth": ci}


def run_one(args, kind, idx):
    conf = args.legacy_conf if kind == "legacy" else args.uring_conf
    out = f"{args.out_dir}/accept-{idx:02d}-{kind}.json"
    log = f"{args.out_dir}/accept-{idx:02d}-{kind}.log"
    run_id = f"accept-{idx:02d}-{kind}"
    cmd = [sys.executable, args.runner, "--repo", args.repo,
           "--harness", args.harness, "--lib", args.lib,
           "--conf", conf, "--calls", str(args.calls),
           "--seconds", str(args.seconds), "--warmup", str(args.warmup),
           "--idle", str(args.idle), "--run-id", run_id,
           "--out", out, "--log", log]
    subprocess.run(["rm", "-rf", "/tmp/fs_stage0_rt"], check=False)
    p = subprocess.run(cmd, capture_output=True, text=True)
    try:
        d = json.load(open(out))
    except Exception:
        return None
    return d


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--runner", required=True)
    ap.add_argument("--harness", required=True)
    ap.add_argument("--lib", required=True)
    ap.add_argument("--legacy-conf", required=True)
    ap.add_argument("--uring-conf", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--calls", type=int, default=5000)
    ap.add_argument("--seconds", type=int, default=2)
    ap.add_argument("--warmup", type=int, default=3)
    ap.add_argument("--idle", type=int, default=1)
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--max-attempts", type=int, default=30)
    ap.add_argument("--cooldown", type=float, default=2.0)
    args = ap.parse_args()

    valid = {"legacy": [], "uring": []}
    attempts = 0
    order = 0
    target_reps = args.reps
    max_reps = max(args.reps, 9)
    while True:
        if len(valid["legacy"]) >= target_reps and len(valid["uring"]) >= target_reps:
            if target_reps < max_reps:
                sl = stats([v["us"] for v in valid["legacy"]])
                su = stats([v["us"] for v in valid["uring"]])
                if sl["iqr_over_median"] > 0.10 or su["iqr_over_median"] > 0.10:
                    print(f"extending repetitions to {max_reps}: IQR/median legacy="
                          f"{sl['iqr_over_median']:.3f} uring={su['iqr_over_median']:.3f}", flush=True)
                    target_reps = max_reps
                    continue
            break
        if attempts >= args.max_attempts:
            print(f"stopping: max attempts {args.max_attempts} reached", flush=True)
            break
        pair_order = ["legacy", "uring"] if (order % 2 == 0) else ["uring", "legacy"]
        order += 1
        for kind in pair_order:
            if len(valid[kind]) >= target_reps:
                continue
            if attempts >= args.max_attempts:
                break
            attempts += 1
            d = run_one(args, kind, attempts)
            if d is None:
                print(f"attempt {attempts} {kind}: no json", flush=True)
                continue
            ok = bool(d.get("valid"))
            val = d.get("cpu_us_per_peer_forwarded_pkt") or 0.0
            print(f"attempt {attempts} {kind}: valid={ok} us={val:.4f} "
                  f"cores={d.get('cores_used', 0):.3f} "
                  f"load={d.get('loadavg1_start', 0):.1f}/{d.get('loadavg1_end', 0):.1f} "
                  f"loss={100*abs((d.get('peer_tx_rtp') or 0)-(d.get('peer_rx_forwarded_valid') or 0))/max(1,d.get('peer_tx_rtp') or 0):.3f}% "
                  f"reasons={d.get('invalid_reasons')}", flush=True)
            if ok:
                valid[kind].append({"file": f"accept-{attempts:02d}-{kind}.json", "us": val})
            time.sleep(args.cooldown)

    out = {"calls": args.calls, "reps_requested": args.reps,
           "valid_legacy": [v["us"] for v in valid["legacy"]],
           "valid_uring": [v["us"] for v in valid["uring"]],
           "files": valid,
           "valid": False, "invalid_reasons": []}
    reasons = out["invalid_reasons"]
    if len(valid["legacy"]) < args.reps or len(valid["uring"]) < args.reps:
        reasons.append("insufficient_valid_reps")
    if valid["legacy"] and valid["uring"]:
        sl = stats([v["us"] for v in valid["legacy"]])
        su = stats([v["us"] for v in valid["uring"]])
        out["stats_legacy"] = sl
        out["stats_uring"] = su
        out["speedup_median"] = sl["median"] / su["median"] if su["median"] else 0.0
        if sl["iqr_over_median"] > 0.10:
            reasons.append("legacy_iqr_over_median_gt_10pct")
        if su["iqr_over_median"] > 0.10:
            reasons.append("uring_iqr_over_median_gt_10pct")
        if out["speedup_median"] < 10.0:
            reasons.append("speedup_median_lt_10x")
    out["valid"] = not reasons
    print(json.dumps(out, indent=2), flush=True)
    with open(f"{args.out_dir}/acceptance-summary.json", "w") as f:
        json.dump(out, f, indent=2)
        f.write("\n")
    return 0 if out["valid"] else 1


if __name__ == "__main__":
    sys.exit(main())

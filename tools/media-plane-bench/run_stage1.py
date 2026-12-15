#!/usr/bin/env python3
"""Run fs_stage0 and emit a Stage 1 schema-v1 JSON run record.

The harness (fs_stage0) measures the real FreeSWITCH bridge/session/RTP path
and writes raw counters.  This wrapper attaches build/run metadata, maps the
raw counters into the v4.2 Stage 1 gate schema, and applies the valid-run
gate mirroring validate_runs.py.
"""
import argparse
import datetime
import hashlib
import json
import os
import platform
import socket
import subprocess
import sys
import tempfile


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def git_commit(repo):
    override = os.environ.get("STAGE1_COMMIT")
    if override:
        # Out-of-tree/VM builds have no .git; keep the dirty marker explicit.
        return override if override.endswith("+dirty") else override + "+dirty"
    try:
        out = subprocess.check_output(["git", "-C", repo, "rev-parse", "HEAD"],
                                      stderr=subprocess.DEVNULL, text=True).strip()
        dirty = subprocess.check_output(["git", "-C", repo, "status", "--porcelain"],
                                        stderr=subprocess.DEVNULL, text=True).strip()
        return out + ("+dirty" if dirty else "")
    except Exception:
        return "unknown"


def cpu_model():
    try:
        with open("/proc/cpuinfo", "r", errors="replace") as f:
            for line in f:
                if line.lower().startswith("model name"):
                    return line.split(":", 1)[1].strip()
    except Exception:
        pass
    return platform.processor() or "unknown"


def gate(d, cores):
    errs = []
    if d.get("schema_version") != 1:
        errs.append("schema_version!=1")
    la0 = d.get("loadavg1_start") or 0
    la1 = d.get("loadavg1_end") or 0
    if cores > 0:
        if la0 > max(2.0, 0.25 * cores):
            errs.append("loadavg_start_too_high")
        if la1 > max(2.0, 0.35 * cores):
            errs.append("loadavg_end_too_high")
    offered = d.get("offered_pps") or 0
    actual = d.get("tx_pps_actual") or 0
    if offered > 0 and abs(actual - offered) / offered > 0.01:
        errs.append("pps_deviation_gt_1pct")
    ptx = d.get("peer_tx_rtp") or 0
    prx = d.get("peer_rx_forwarded_valid") or 0
    if ptx > 0 and abs(ptx - prx) / ptx > 0.002:
        errs.append("loss_ratio_gt_0.2pct")
    if (d.get("peer_tx_errors") or 0) != 0:
        errs.append("peer_tx_errors")
    if (d.get("lat_clipped_over_1s") or 0) != 0:
        errs.append("lat_clipped")
    if not (d.get("path_proof") or {}).get("ok"):
        errs.append("path_proof_not_ok")
    orc = d.get("oracle") or {}
    if not orc.get("ok"):
        errs.append("oracle_not_ok")
    for k in ("bad_version", "bad_pt", "bad_len", "bad_frame_len", "bad_ccxp",
              "source_drops", "seq_gaps", "ts_jumps", "ssrc_changes",
              "payload_mismatch", "marker_mismatch", "seq_map_mismatch",
              "ts_map_mismatch", "ssrc_map_mismatch", "pt_map_mismatch",
              "duplicate_packets", "out_of_order"):
        if orc.get(k, 0) != 0:
            errs.append("oracle_nonzero:" + k)
    return errs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", default=os.getcwd())
    ap.add_argument("--harness", required=True)
    ap.add_argument("--lib", required=True)
    ap.add_argument("--conf", required=True)
    ap.add_argument("--calls", type=int, default=5000)
    ap.add_argument("--pps", type=int, default=50)
    ap.add_argument("--seconds", type=int, default=2)
    ap.add_argument("--warmup", type=int, default=3)
    ap.add_argument("--idle", type=int, default=1)
    ap.add_argument("--mode", default="proxy", choices=["proxy", "normal"])
    ap.add_argument("--timer", default="ticking", choices=["ticking", "notick"])
    ap.add_argument("--rtcp", default="off", choices=["off", "on"])
    ap.add_argument("--peer-workers", type=int, default=0)
    ap.add_argument("--run-id", default="")
    ap.add_argument("--out", required=True)
    ap.add_argument("--log", default="")
    ap.add_argument("--cflags", default=os.environ.get(
        "STAGE1_CFLAGS",
        "libfreeswitch: zig cc ReleaseFast -Dcpu=baseline; harness: cc -O2 gnu99"))
    args = ap.parse_args()

    raw_path = args.out + ".raw.json"
    try:
        os.unlink(raw_path)
    except FileNotFoundError:
        pass
    cmd = [args.harness, "--calls", str(args.calls), "--mode", args.mode,
           "--timer", args.timer, "--seconds", str(args.seconds),
           "--warmup", str(args.warmup), "--idle", str(args.idle),
           "--pps", str(args.pps), "--json", raw_path, "--conf", args.conf,
           "--rtcp", args.rtcp]
    if args.peer_workers > 0:
        cmd += ["--peer-workers", str(args.peer_workers)]
    env = os.environ.copy()
    libdir = os.path.dirname(os.path.abspath(args.lib))
    deps = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = libdir + ((":" + deps) if deps else "")
    logf = open(args.log, "w") if args.log else subprocess.DEVNULL
    try:
        proc = subprocess.run(cmd, env=env, stdout=logf, stderr=subprocess.STDOUT,
                              timeout=max(120, args.seconds + args.warmup + 120))
    finally:
        if args.log:
            logf.close()
    if proc.returncode != 0:
        print(f"harness failed rc={proc.returncode} for {args.out}", file=sys.stderr)
    try:
        with open(raw_path) as f:
            raw = json.load(f)
    except Exception as e:
        print(f"cannot read raw json {raw_path}: {e}", file=sys.stderr)
        return 2

    cores = os.cpu_count() or 1
    tx = int(raw.get("tx_packets", 0))
    rx = int(raw.get("rx_packets", 0))
    off = raw.get("oracle", {})
    pp = raw.get("path_proof", {})
    now = datetime.datetime.now(datetime.timezone.utc)
    run_id = args.run_id or now.strftime("%Y%m%dT%H%M%SZ") + f"-{args.calls}"

    libtool_bin = os.path.join(os.path.dirname(os.path.abspath(args.harness)), ".libs",
                               os.path.basename(args.harness))
    binary_file = libtool_bin if os.path.isfile(libtool_bin) else args.harness
    rec = {
        "schema_version": 1,
        "run_id": run_id,
        "timestamp_utc": now.isoformat(),
        "host": socket.gethostname(),
        "kernel": platform.release(),
        "cpu": cpu_model(),
        "cores": cores,
        "loadavg1_start": raw.get("loadavg1_start", 0.0),
        "loadavg1_end": raw.get("loadavg1_end", 0.0),
        "commit": git_commit(args.repo),
        "binary_sha256": sha256_file(binary_file),
        "lib_sha256": sha256_file(args.lib),
        "harness_sha256": sha256_file(os.path.join(args.repo, "tools/media-plane-bench/fs_stage0.c")),
        "cflags": args.cflags,
        "config": os.path.abspath(args.conf),
        "calls": raw.get("calls", args.calls),
        "legs": raw.get("legs", args.calls * 2),
        "pps_per_leg": raw.get("pps_per_leg", args.pps),
        "seconds": raw.get("seconds", args.seconds),
        "warmup_seconds": raw.get("warmup_seconds", args.warmup),
        "idle_seconds": raw.get("idle_seconds", args.idle),
        "offered_pps": raw.get("offered_pps", raw.get("legs", args.calls * 2) * args.pps),
        "tx_pps_actual": raw.get("tx_pps_actual", 0.0),
        "peer_tx_rtp": tx,
        "peer_rx_forwarded_valid": rx,
        "fs_rx_rtp_valid": raw.get("fs_rx_rtp_valid", 0),
        "fs_tx_rtp_attempt": raw.get("fs_tx_rtp_attempt", 0),
        "fs_tx_rtp_success": raw.get("fs_tx_rtp_success", 0),
        "fs_tx_rtp_drop": raw.get("fs_tx_rtp_drop", 0),
        "peer_tx_errors": pp.get("peer_tx_errors", 0),
        "drops": raw.get("drops", {"delta": tx - rx}),
        "cpu_measure_s": raw.get("cpu_measure_s", 0.0),
        "cores_used": raw.get("cores_used", 0.0),
        "cpu_us_per_peer_forwarded_pkt": raw.get("cpu_us_per_peer_forwarded_pkt", raw.get("cpu_us_per_rx_pkt", 0.0)),
        "cpu_us_per_fs_rx_valid_pkt": (
            raw.get("cpu_measure_s", 0.0) * 1e6 / raw.get("fs_rx_rtp_valid", 0)
        ) if raw.get("fs_rx_rtp_valid", 0) else 0.0,
        "path_proof": pp,
        "oracle": off,
        "valid": False,
        "invalid_reasons": [],
        "rss_peak_kb": raw.get("fs_maxrss_kb", 0),
        "rss_per_leg_kb": raw.get("rss_per_leg_kb", 0.0),
        "rtcp_mode": raw.get("rtcp_mode", args.rtcp),
        "rtcp_packets_tx": raw.get("rtcp_packets_tx", 0),
        "rtcp_packets_rx": raw.get("rtcp_packets_rx", 0),
        "latency_us": raw.get("latency_us", {"p50": 0.0, "p99": 0.0, "p999": 0.0}),
        "syscalls": raw.get("syscalls", {}),
        "lat_clipped_over_1s": raw.get("lat_clipped_over_1s", 0),
        # stage0 extras retained for diagnostics
        "stage0": {
            "cpu_us_per_rx_pkt": raw.get("cpu_us_per_rx_pkt", 0.0),
            "cpu_us_per_processed_pkt": raw.get("cpu_us_per_processed_pkt", 0.0),
            "idle_cores": raw.get("idle_cores", 0.0),
            "rx_pps_actual": raw.get("rx_pps_actual", 0.0),
            "lat_samples": raw.get("lat_samples", 0),
            "lane_pairs": pp.get("lane_pairs", 0),
            "dataplane_enabled": pp.get("dataplane_enabled", 0),
            "wall_measure_s": raw.get("wall_measure_s", 0.0),
        },
    }
    errs = gate(rec, cores)
    rec["invalid_reasons"] = errs
    rec["valid"] = len(errs) == 0
    with open(args.out, "w") as f:
        json.dump(rec, f, indent=2, sort_keys=True)
        f.write("\n")
    print(json.dumps({
        "out": args.out, "run_id": run_id, "valid": rec["valid"],
        "invalid_reasons": errs, "calls": rec["calls"],
        "cpu_us_per_rx_pkt": raw.get("cpu_us_per_rx_pkt", 0.0),
        "cores_used": raw.get("cores_used", 0.0),
        "loadavg1_start": rec["loadavg1_start"], "loadavg1_end": rec["loadavg1_end"],
        "loss_pct": (100.0 * abs(tx - rx) / tx) if tx else 0.0,
        "latency_us": rec["latency_us"],
    }))
    return 0 if rec["valid"] else 1


if __name__ == "__main__":
    sys.exit(main())

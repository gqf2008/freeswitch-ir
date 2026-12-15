#!/usr/bin/env python3
"""Validate Stage 1 benchmark run JSON files against the v4.2 gate contract."""
import json, math, sys

REQUIRED = [
    "schema_version", "run_id", "timestamp_utc", "host", "kernel", "cpu", "cores",
    "loadavg1_start", "loadavg1_end", "commit", "binary_sha256", "lib_sha256",
    "harness_sha256", "cflags", "config", "calls", "legs", "pps_per_leg",
    "seconds", "warmup_seconds", "idle_seconds", "offered_pps", "tx_pps_actual",
    "peer_tx_rtp", "peer_rx_forwarded_valid", "fs_rx_rtp_valid",
    "fs_tx_rtp_attempt", "fs_tx_rtp_success", "fs_tx_rtp_drop",
    "peer_tx_errors", "drops", "cpu_measure_s", "cores_used",
    "cpu_us_per_peer_forwarded_pkt", "cpu_us_per_fs_rx_valid_pkt",
    "path_proof", "oracle", "valid", "invalid_reasons",
    "rss_peak_kb", "rss_per_leg_kb", "rtcp_mode", "rtcp_packets_tx",
    "latency_us", "syscalls", "lat_clipped_over_1s",
]
ORACLE_ZERO = [
    "bad_version", "bad_pt", "bad_len", "bad_frame_len", "bad_ccxp",
    "source_drops", "seq_gaps", "ts_jumps", "ssrc_changes", "payload_mismatch",
    "marker_mismatch", "seq_map_mismatch", "ts_map_mismatch",
    "ssrc_map_mismatch", "pt_map_mismatch", "duplicate_packets", "out_of_order",
]

def check(d):
    errs = []
    for k in REQUIRED:
        if k not in d:
            errs.append("missing:" + k)
    if d.get("schema_version") != 1:
        errs.append("schema_version!=1")
    ncpu = d.get("cores") or 0
    la0 = d.get("loadavg1_start") or 0
    la1 = d.get("loadavg1_end") or 0
    if ncpu > 0:
        if la0 > max(2.0, 0.25 * ncpu):
            errs.append("loadavg_start_too_high")
        if la1 > max(2.0, 0.35 * ncpu):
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
    pp = d.get("path_proof") or {}
    if not pp.get("ok"):
        errs.append("path_proof_not_ok")
    orc = d.get("oracle") or {}
    if not orc.get("ok"):
        errs.append("oracle_not_ok")
    for k in ORACLE_ZERO:
        if orc.get(k, 0) != 0:
            errs.append("oracle_nonzero:" + k)
    if d.get("valid") is not True:
        errs.append("valid_not_true")
    if bool(errs) and d.get("valid") is True:
        errs.append("valid_true_but_gate_failed")
    return errs

def main(argv):
    rc = 0
    for path in argv[1:]:
        try:
            d = json.load(open(path))
        except Exception as e:
            print(f"{path}: JSON error: {e}")
            rc = 2
            continue
        errs = check(d)
        if errs:
            print(f"{path}: INVALID: {'; '.join(errs)}")
            rc = max(rc, 1)
        else:
            print(f"{path}: OK")
    return rc

if __name__ == "__main__":
    sys.exit(main(sys.argv))

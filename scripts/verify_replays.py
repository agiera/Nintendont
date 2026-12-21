#!/usr/bin/env python3
"""Stdlib-only verification CLI for Slippi Nintendont docs/VERIFICATION_PLAN.md.

Subcommands:
  check-csv    Summarize & validate /lag/lag_*.csv files against T1.1/T2.1 thresholds
  compare-ab   Compare LAG-CMP vs LAG-CTL CSV groups (Mann-Whitney U) for T1.2
  check-usb    Validate /Slippi/Game_*.slp, /ftpq/*.ftpq (v1/v2), and optional server SHA-256 parity
  check-diag   Validate .diag.json (v2/v3) files or log streams against Section 6 alert thresholds
  seed-poison  Create synthetic 332-byte v2 .ftpq records (future timestamps) for T4.3
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import pathlib
import re
import statistics
import struct
import sys
from typing import Any

SLP_HEADER = b"{U\x03raw[$U#l"
FTPQ_V1_FMT = ">64s256sII"
FTPQ_V2_FMT = ">64s256sIII"
FTPQ_V1_SIZE = struct.calcsize(FTPQ_V1_FMT)  # 328
FTPQ_V2_SIZE = struct.calcsize(FTPQ_V2_FMT)  # 332

PAUSE_THRESHOLD_US = 100_000
MAX_LOOP_PASS_US = 3_000
MAX_BACKLOG_T2_BYTES = 1_572_864  # 50% of 3 MB SlipMem
DIAG_BACKLOG_WARN_BYTES = 1_000_000


def expand_paths(paths: list[str], patterns: tuple[str, ...]) -> list[pathlib.Path]:
    result: list[pathlib.Path] = []
    seen: set[pathlib.Path] = set()
    for raw in paths:
        p = pathlib.Path(raw)
        if p.is_dir():
            for pat in patterns:
                for match in sorted(p.rglob(pat)):
                    rp = match.resolve()
                    if rp not in seen:
                        seen.add(rp)
                        result.append(match)
        elif p.exists():
            rp = p.resolve()
            if rp not in seen:
                seen.add(rp)
                result.append(p)
        else:
            print(f"WARNING: path not found: {raw}", file=sys.stderr)
    return result


def parse_kv_header(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    body = line.lstrip("#").strip()
    for part in body.split(","):
        if "=" in part:
            k, v = part.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def percentile(values: list[int], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    if len(ordered) == 1:
        return float(ordered[0])
    pos = (len(ordered) - 1) * (pct / 100.0)
    lo = math.floor(pos)
    hi = math.ceil(pos)
    if lo == hi:
        return float(ordered[lo])
    return ordered[lo] + (ordered[hi] - ordered[lo]) * (pos - lo)


def parse_int(d: dict[str, str], key: str, default: int = 0) -> int:
    val = d.get(key)
    if val is None or val == "":
        return default
    try:
        return int(val, 0)
    except ValueError:
        return default


def parse_csv_file(path: pathlib.Path) -> dict[str, Any]:
    hdr_main: dict[str, str] = {}
    hdr_ftp: dict[str, str] = {}
    dts_all: list[int] = []
    dts_nopause: list[int] = []
    loops_all: list[int] = []
    pauses = 0
    rows = 0
    with path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            s = line.strip()
            if not s:
                continue
            if s.startswith("#"):
                kv = parse_kv_header(s)
                if "mode" in kv or "frames" in kv:
                    hdr_main.update(kv)
                if "ftp_bytes" in kv or "ftp_max_backlog" in kv or "ftp_cancel" in kv:
                    hdr_ftp.update(kv)
                continue
            if s.startswith("frame,"):
                continue
            parts = s.split(",")
            if len(parts) < 3:
                continue
            try:
                dt_us = int(parts[1])
                loop_us = int(parts[2])
            except ValueError:
                continue
            rows += 1
            dts_all.append(dt_us)
            loops_all.append(loop_us)
            if dt_us > PAUSE_THRESHOLD_US:
                pauses += 1
            else:
                dts_nopause.append(dt_us)

    # Prefer row-derived metrics when rows are present, fall back to header.
    frames = rows if rows > 0 else parse_int(hdr_main, "frames")
    over_20_raw = sum(1 for x in dts_all if x > 20_000) if rows else parse_int(hdr_main, "over_20ms")
    over_25_raw = sum(1 for x in dts_all if x > 25_000) if rows else parse_int(hdr_main, "over_25ms")
    over_20_np = sum(1 for x in dts_nopause if x > 20_000) if rows else over_20_raw
    over_25_np = sum(1 for x in dts_nopause if x > 25_000) if rows else over_25_raw
    max_dt_raw = max(dts_all) if dts_all else parse_int(hdr_main, "max_dt_us")
    max_dt_np = max(dts_nopause) if dts_nopause else 0
    max_loop_us = max(loops_all) if loops_all else parse_int(hdr_main, "max_loop_us")
    loop_over_5 = sum(1 for x in loops_all if x > 5_000) if rows else parse_int(hdr_main, "loop_over_5ms")
    loop_over_10 = sum(1 for x in loops_all if x > 10_000) if rows else parse_int(hdr_main, "loop_over_10ms")

    truncated = parse_int(hdr_main, "truncated")
    drift_ms = parse_int(hdr_main, "drift_ms")
    ftp_bytes = parse_int(hdr_ftp, "ftp_bytes")
    ftp_max_backlog = parse_int(hdr_ftp, "ftp_max_backlog")
    ftp_cancel = parse_int(hdr_ftp, "ftp_cancel")

    reasons: list[str] = []
    if loop_over_5 != 0:
        reasons.append(f"loop_over_5ms={loop_over_5}")
    if max_loop_us >= MAX_LOOP_PASS_US:
        reasons.append(f"max_loop_us={max_loop_us}>={MAX_LOOP_PASS_US}")
    if ftp_cancel == 3:
        reasons.append("ftp_cancel=3(SLP_READ_OVERFLOW)")
    if ftp_max_backlog >= MAX_BACKLOG_T2_BYTES:
        reasons.append(f"backlog={ftp_max_backlog}>={MAX_BACKLOG_T2_BYTES}")
    if truncated != 0:
        reasons.append(f"truncated={truncated}")

    return {
        "name": path.name,
        "mode": hdr_main.get("mode", "?"),
        "frames": frames,
        "pauses": pauses,
        "over_20ms_raw": over_20_raw,
        "over_25ms_raw": over_25_raw,
        "over_20ms": over_20_np,
        "over_25ms": over_25_np,
        "p50_dt_us": percentile(dts_nopause, 50.0),
        "p99_dt_us": percentile(dts_nopause, 99.0),
        "max_dt_raw": max_dt_raw,
        "max_dt_us": max_dt_np,
        "max_loop_us": max_loop_us,
        "loop_over_5ms": loop_over_5,
        "loop_over_10ms": loop_over_10,
        "drift_ms": drift_ms,
        "truncated": truncated,
        "ftp_bytes": ftp_bytes,
        "ftp_max_backlog": ftp_max_backlog,
        "ftp_cancel": ftp_cancel,
        "pass": len(reasons) == 0,
        "fail_reasons": reasons,
    }


def cmd_check_csv(args: argparse.Namespace) -> int:
    files = expand_paths(args.paths, ("lag_*.csv", "*.csv"))
    # Deduplicate while preserving order.
    seen: set[pathlib.Path] = set()
    unique_files: list[pathlib.Path] = []
    for f in files:
        rp = f.resolve()
        if rp not in seen:
            seen.add(rp)
            unique_files.append(f)

    if not unique_files:
        print("ERROR: no CSV files found", file=sys.stderr)
        return 2

    print("| File | Mode | Frames | Pauses | >20/>25ms (np) | p50/p99/max dt (µs) | max_loop (µs) | lp>5/>10 | drift (ms) | trunc | ftp_bytes | backlog | cancel | Status |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|")
    any_fail = False
    for f in unique_files:
        s = parse_csv_file(f)
        if not s["pass"]:
            any_fail = True
        status = "PASS" if s["pass"] else f"FAIL ({'; '.join(s['fail_reasons'])})"
        print(
            f"| {s['name']} | {s['mode']} | {s['frames']} | {s['pauses']} | "
            f"{s['over_20ms']}/{s['over_25ms']} | "
            f"{s['p50_dt_us']:.0f}/{s['p99_dt_us']:.0f}/{s['max_dt_us']} | "
            f"{s['max_loop_us']} | {s['loop_over_5ms']}/{s['loop_over_10ms']} | "
            f"{s['drift_ms']} | {s['truncated']} | {s['ftp_bytes']} | "
            f"{s['ftp_max_backlog']} | {s['ftp_cancel']} | {status} |"
        )
    return 1 if any_fail else 0


def mann_whitney_u_pvalue(xs: list[float], ys: list[float]) -> tuple[float, float, float]:
    """Two-sided Mann-Whitney U with tie correction and normal approximation."""
    n1 = len(xs)
    n2 = len(ys)
    if n1 == 0 or n2 == 0:
        return 0.0, 0.0, 1.0
    combined = sorted([(v, 0) for v in xs] + [(v, 1) for v in ys], key=lambda t: t[0])
    ranks = [0.0] * len(combined)
    tie_sum = 0.0
    i = 0
    n = len(combined)
    while i < n:
        j = i
        while j + 1 < n and combined[j + 1][0] == combined[i][0]:
            j += 1
        avg_rank = (i + j) / 2.0 + 1.0
        for k in range(i, j + 1):
            ranks[k] = avg_rank
        t = j - i + 1
        if t > 1:
            tie_sum += t * t * t - t
        i = j + 1

    r1 = sum(r for r, (_, grp) in zip(ranks, combined) if grp == 0)
    u1 = r1 - n1 * (n1 + 1) / 2.0
    u2 = n1 * n2 - u1
    u = min(u1, u2)
    mu = n1 * n2 / 2.0
    if n <= 1:
        return u, 0.0, 1.0
    var = (n1 * n2 / 12.0) * ((n + 1.0) - tie_sum / (n * (n - 1.0)))
    if var <= 0.0:
        return u, 0.0, 1.0
    z = (u - mu) / math.sqrt(var)
    p = math.erfc(abs(z) / math.sqrt(2.0))
    return u, z, p


def cmd_compare_ab(args: argparse.Namespace) -> int:
    cmp_files = expand_paths(args.cmp, ("lag_*.csv", "*.csv"))
    ctl_files = expand_paths(args.ctl, ("lag_*.csv", "*.csv"))
    if not cmp_files or not ctl_files:
        print("ERROR: both --cmp and --ctl require at least one CSV file", file=sys.stderr)
        return 2

    cmp_stats = [parse_csv_file(p) for p in cmp_files]
    ctl_stats = [parse_csv_file(p) for p in ctl_files]

    print(f"T1.2 A/B Comparison: LAG-CMP (n={len(cmp_stats)}) vs LAG-CTL (n={len(ctl_stats)}) [pauses >{PAUSE_THRESHOLD_US}us excluded]")
    print()
    print("| Metric | CMP Mean | CMP Median | CTL Mean | CTL Median | Rel Diff (Mean) | MW-U | Z | p-value |")
    print("|---|---:|---:|---:|---:|---:|---:|---:|---:|")

    metrics = [
        ("over_20ms", "over_20ms"),
        ("over_25ms", "over_25ms"),
        ("p99_dt_us", "p99_dt_us"),
        ("max_loop_us", "max_loop_us"),
    ]
    metric_results: dict[str, dict[str, float]] = {}
    for label, key in metrics:
        xs = [float(s[key]) for s in cmp_stats]
        ys = [float(s[key]) for s in ctl_stats]
        x_mean = statistics.mean(xs)
        y_mean = statistics.mean(ys)
        x_med = statistics.median(xs)
        y_med = statistics.median(ys)
        rel = ((x_mean - y_mean) / y_mean * 100.0) if y_mean != 0 else (0.0 if x_mean == 0 else float("inf"))
        u, z, p = mann_whitney_u_pvalue(xs, ys)
        metric_results[key] = {"x_mean": x_mean, "y_mean": y_mean, "p": p}
        rel_str = "inf" if math.isinf(rel) else f"{rel:+.2f}%"
        print(f"| {label} | {x_mean:.2f} | {x_med:.2f} | {y_mean:.2f} | {y_med:.2f} | {rel_str} | {u:.1f} | {z:+.3f} | {p:.4f} |")

    failures: list[str] = []
    for s in cmp_stats:
        if s["loop_over_5ms"] != 0:
            failures.append(f"{s['name']}: loop_over_5ms={s['loop_over_5ms']}")
        if s["max_loop_us"] >= MAX_LOOP_PASS_US:
            failures.append(f"{s['name']}: max_loop_us={s['max_loop_us']} >= {MAX_LOOP_PASS_US}")

    # Check CMP p99_dt_us mean within +5% of CTL mean.
    p99_cmp = metric_results["p99_dt_us"]["x_mean"]
    p99_ctl = metric_results["p99_dt_us"]["y_mean"]
    if p99_ctl > 0 and p99_cmp > p99_ctl * 1.05:
        failures.append(f"p99_dt_us mean regression: CMP={p99_cmp:.1f} > 1.05*CTL={p99_ctl * 1.05:.1f}")

    # Check over_20ms mean within +/-5% when CTL baseline is nonzero; allow <= 1 frame jitter if CTL is 0.
    o20_cmp = metric_results["over_20ms"]["x_mean"]
    o20_ctl = metric_results["over_20ms"]["y_mean"]
    if o20_ctl > 0:
        if o20_cmp > o20_ctl * 1.05:
            failures.append(f"over_20ms mean regression: CMP={o20_cmp:.2f} > 1.05*CTL={o20_ctl * 1.05:.2f}")
    elif o20_cmp > 0:
        failures.append(f"over_20ms regression: CMP mean={o20_cmp:.2f} while CTL mean=0")

    print()
    if failures:
        print("RESULT: FAIL")
        for r in failures:
            print(f"  - {r}")
        return 1
    print("RESULT: PASS (no Starlet starvation and CMP frame timings within T1.2 tolerance)")
    return 0


def extract_ubjson_footer_info(footer: bytes) -> dict[str, Any]:
    info: dict[str, Any] = {}
    m_start = re.search(rb"U\x07startAtSU(.)", footer)
    if m_start:
        ln = m_start.group(1)[0]
        off = m_start.end()
        if off + ln <= len(footer):
            info["startAt"] = footer[off : off + ln].decode("ascii", errors="replace")
    m_last = re.search(rb"U\x09lastFramel(....)", footer, re.DOTALL)
    if m_last:
        info["lastFrame"] = struct.unpack(">i", m_last.group(1))[0]
    return info


def check_slp_file(path: pathlib.Path) -> tuple[dict[str, Any], list[str]]:
    data = path.read_bytes()
    errs: list[str] = []
    info: dict[str, Any] = {
        "name": path.name,
        "size": len(data),
        "raw_len": 0,
        "sha256": hashlib.sha256(data).hexdigest(),
    }
    if len(data) <= 32:
        errs.append(f"file too small ({len(data)} B)")
        return info, errs
    if data[:11] != SLP_HEADER:
        errs.append("bad UBJSON header")
        return info, errs
    raw_len = struct.unpack(">I", data[11:15])[0]
    info["raw_len"] = raw_len
    if raw_len == 0:
        errs.append("unpatched raw_len == 0 (unclosed file)")
    if 15 + raw_len >= len(data):
        errs.append(f"truncated before footer (file={len(data)}, 15+raw_len={15 + raw_len})")
    if len(data) > 15 and data[15] != 0x35:
        errs.append(f"raw stream starts with 0x{data[15]:02X}, expected 0x35")
    if 15 + raw_len < len(data):
        footer = data[15 + raw_len :]
        if not (footer.startswith(b"U\x08metadata{") and footer.endswith(b"}}")):
            errs.append("malformed UBJSON metadata footer")
        else:
            info.update(extract_ubjson_footer_info(footer))
    return info, errs


def parse_ftpq_file(path: pathlib.Path) -> tuple[dict[str, Any], str | None]:
    raw = path.read_bytes()
    if len(raw) == FTPQ_V2_SIZE:
        local_b, remote_b, offset, complete, attempts = struct.unpack(FTPQ_V2_FMT, raw)
        ver = 2
    elif len(raw) == FTPQ_V1_SIZE:
        local_b, remote_b, offset, complete = struct.unpack(FTPQ_V1_FMT, raw)
        attempts = 0
        ver = 1
    else:
        return {"name": path.name, "size": len(raw)}, f"unexpected size {len(raw)} B (expected {FTPQ_V1_SIZE} or {FTPQ_V2_SIZE})"

    local_path = local_b.split(b"\x00", 1)[0].decode("ascii", errors="replace")
    remote_path = remote_b.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    return {
        "name": path.name,
        "version": ver,
        "local_path": local_path,
        "remote_path": remote_path,
        "offset": offset,
        "complete": complete,
        "attempts": attempts,
    }, None


def cmd_check_usb(args: argparse.Namespace) -> int:
    usb_root = pathlib.Path(args.usb_root)
    if not usb_root.is_dir():
        print(f"ERROR: USB root does not exist: {usb_root}", file=sys.stderr)
        return 2

    any_fail = False
    ftpq_dir = usb_root / "ftpq"
    ftpq_files = sorted(ftpq_dir.glob("*.ftpq")) if ftpq_dir.is_dir() else []
    print(f"=== /ftpq/*.ftpq Queue Markers ({len(ftpq_files)}) ===")
    if ftpq_files:
        for fq in ftpq_files:
            rec, err = parse_ftpq_file(fq)
            if err:
                print(f"  FAIL {fq.name}: {err}")
                any_fail = True
            else:
                print(
                    f"  {fq.name} [v{rec['version']}]: local={rec['local_path']} "
                    f"remote={rec['remote_path']} offset={rec['offset']} "
                    f"complete={rec['complete']} attempts={rec['attempts']}"
                )
        if not args.allow_ftpq:
            print("FAIL: undrained .ftpq markers remain (pass --allow-ftpq to permit)")
            any_fail = True
    else:
        print("  (none)")

    slippi_dir = usb_root / "Slippi"
    slp_files = sorted(slippi_dir.glob("Game_*.slp")) if slippi_dir.is_dir() else []
    print(f"\n=== Local /Slippi/Game_*.slp ({len(slp_files)}) ===")
    if not slp_files:
        print("FAIL: no Game_*.slp files found")
        return 1

    server_hashes: dict[str, str] = {}
    if args.server_dir:
        sdir = pathlib.Path(args.server_dir)
        if not sdir.is_dir():
            print(f"ERROR: --server-dir does not exist: {sdir}", file=sys.stderr)
            return 2
        for sp in sdir.rglob("Game_*.slp"):
            digest = hashlib.sha256(sp.read_bytes()).hexdigest()
            server_hashes[digest] = sp.name
        print(f"Loaded {len(server_hashes)} unique server Game_*.slp SHA-256 digests from {sdir}")

    print("| File | Size | raw_len | lastFrame | startAt | SHA-256 (12) | Status |")
    print("|---|---:|---:|---:|---|---|---|")
    for slp in slp_files:
        info, errs = check_slp_file(slp)
        if args.server_dir and info["sha256"] not in server_hashes:
            errs.append("missing or hash mismatch on server")
        if errs:
            any_fail = True
            status = f"FAIL ({'; '.join(errs)})"
        else:
            status = "PASS"
        print(
            f"| {info['name']} | {info['size']} | {info['raw_len']} | "
            f"{info.get('lastFrame', '-')} | {info.get('startAt', '-')} | "
            f"{info['sha256'][:12]} | {status} |"
        )

    return 1 if any_fail else 0


def load_diag_objects(paths: list[pathlib.Path]) -> list[tuple[str, dict[str, Any]]]:
    objs: list[tuple[str, dict[str, Any]]] = []
    for p in paths:
        text = p.read_text(encoding="utf-8", errors="replace")
        stripped = text.strip()
        if p.name.endswith(".json") or stripped.startswith("{"):
            try:
                data = json.loads(stripped)
                if isinstance(data, dict):
                    objs.append((p.name, data))
                    continue
            except json.JSONDecodeError as exc:
                print(f"WARNING: failed to parse JSON in {p}: {exc}", file=sys.stderr)
                continue
        for lineno, line in enumerate(text.splitlines(), 1):
            if "[FTP][DIAG]" in line or '"version":' in line:
                idx = line.find("{")
                if idx == -1:
                    continue
                try:
                    data = json.loads(line[idx:])
                    if isinstance(data, dict):
                        objs.append((f"{p.name}:{lineno}", data))
                except json.JSONDecodeError:
                    continue
    return objs


def check_diag_obj(d: dict[str, Any]) -> list[str]:
    alerts: list[str] = []
    ver = d.get("version", 0)
    if d.get("cancel_reason") == 3:
        alerts.append("CRITICAL: cancel_reason=3 (SLP_READ_OVERFLOW)")
    if d.get("local_available") == 0:
        alerts.append("WARN: local_available=0")
    max_backlog = d.get("max_backlog", 0)
    if isinstance(max_backlog, (int, float)) and max_backlog > DIAG_BACKLOG_WARN_BYTES:
        alerts.append(f"WARN: max_backlog={max_backlog}>{DIAG_BACKLOG_WARN_BYTES}")
    tcp = d.get("tcp") or {}
    if tcp.get("mss_min") == 536 and d.get("stalls", 0) > 50:
        alerts.append(f"WARN: mss_min=536 with stalls={d.get('stalls')}")
    if ver >= 3:
        st = d.get("storage") or {}
        if st.get("slp_ok") == 0:
            alerts.append("CRITICAL: storage.slp_ok=0")
        if st.get("spool_ok") == 0:
            alerts.append("WARN: storage.spool_ok=0")
        if isinstance(st.get("usb_max_write_ms"), (int, float)) and st["usb_max_write_ms"] > 1000:
            alerts.append(f"WARN: storage.usb_max_write_ms={st['usb_max_write_ms']}>1000")
        if isinstance(st.get("pending_ftpq_count"), (int, float)) and st["pending_ftpq_count"] > 3:
            alerts.append(f"WARN: storage.pending_ftpq_count={st['pending_ftpq_count']}>3")
        if d.get("ios_ver") != 58:
            alerts.append(f"WARN: ios_ver={d.get('ios_ver')} (expected 58)")
        if d.get("rtc_epoch_suspect") == 1:
            alerts.append("WARN: rtc_epoch_suspect=1")
    return alerts


def cmd_check_diag(args: argparse.Namespace) -> int:
    paths = expand_paths(args.paths, ("*.diag.json", "*.json", "*.log"))
    if not paths:
        print("ERROR: no diagnostic files found", file=sys.stderr)
        return 2
    objs = load_diag_objects(paths)
    if not objs:
        print("ERROR: no diagnostic JSON payloads found", file=sys.stderr)
        return 2

    any_alert = False
    for label, obj in objs:
        alerts = check_diag_obj(obj)
        ver = obj.get("version", "?")
        if alerts:
            any_alert = True
            print(f"ALERT {label} [v{ver}]: " + "; ".join(alerts))
        else:
            print(f"PASS  {label} [v{ver}]")
    return 1 if any_alert else 0


def cmd_seed_poison(args: argparse.Namespace) -> int:
    mac = args.mac.upper().replace(":", "").replace("-", "")
    if not re.fullmatch(r"[0-9A-F]{12}", mac):
        print("ERROR: --mac must be 12 hex characters", file=sys.stderr)
        return 2
    usb_root = pathlib.Path(args.usb_root)
    slpz_dir = usb_root / "slpz"
    ftpq_dir = usb_root / "ftpq"
    slpz_dir.mkdir(parents=True, exist_ok=True)
    ftpq_dir.mkdir(parents=True, exist_ok=True)

    remote_prefix = args.remote_dir.strip("/")
    nick_seg = f".{args.nick}" if args.nick else ""
    specs = [
        ("M4", "20990101T000001", "553 poison (create matching server reject rule for *M4*.slpz)"),
        ("M5", "20990101T000002", "oversized server SIZE (pre-seed server .slpz > local size)"),
        ("M6", "20990101T000003", "orphan missing .slpz (do NOT create local .slpz; expects auto-unlink)"),
    ]
    for tag, ts, desc in specs:
        stem = f"Game_{mac}_{ts}_{tag}"
        local_path = f"/slpz/{stem}.slpz"
        remote_name = f"{stem}{nick_seg}.slp"
        remote_path = f"{remote_prefix}/{remote_name}" if remote_prefix else remote_name
        local_b = local_path.encode("ascii")
        remote_b = remote_path.encode("utf-8")
        if len(local_b) >= 64 or len(remote_b) >= 256:
            print(f"ERROR: path too long for {tag}: local={len(local_b)} remote={len(remote_b)}", file=sys.stderr)
            return 2
        payload = struct.pack(FTPQ_V2_FMT, local_b, remote_b, 0, 1, 0)
        out_path = ftpq_dir / f"{stem}.ftpq"
        out_path.write_bytes(payload)
        print(f"Wrote {out_path} ({len(payload)} B) -> {desc}")
        if tag in ("M4", "M5"):
            slpz_path = slpz_dir / f"{stem}.slpz"
            if not slpz_path.exists():
                slpz_path.write_bytes(b"POISON_TEST_PLACEHOLDER_" + tag.encode("ascii"))
                print(f"  Created placeholder {slpz_path}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    p_csv = sub.add_parser("check-csv", help="Summarize and validate lag_*.csv files")
    p_csv.add_argument("paths", nargs="+")
    p_csv.set_defaults(func=cmd_check_csv)

    p_ab = sub.add_parser("compare-ab", help="Compare LAG-CMP vs LAG-CTL CSV groups (T1.2)")
    p_ab.add_argument("--cmp", nargs="+", required=True)
    p_ab.add_argument("--ctl", nargs="+", required=True)
    p_ab.set_defaults(func=cmd_compare_ab)

    p_usb = sub.add_parser("check-usb", help="Validate USB .slp/.ftpq and optional server SHA-256 parity")
    p_usb.add_argument("usb_root")
    p_usb.add_argument("--server-dir", default=None)
    p_usb.add_argument("--allow-ftpq", action="store_true")
    p_usb.set_defaults(func=cmd_check_usb)

    p_diag = sub.add_parser("check-diag", help="Validate .diag.json (v2/v3) payloads against Section 6 thresholds")
    p_diag.add_argument("paths", nargs="+")
    p_diag.set_defaults(func=cmd_check_diag)

    p_seed = sub.add_parser("seed-poison", help="Seed synthetic 332-byte v2 .ftpq markers for T4.3")
    p_seed.add_argument("usb_root")
    p_seed.add_argument("--mac", required=True)
    p_seed.add_argument("--remote-dir", default="")
    p_seed.add_argument("--nick", default="")
    p_seed.set_defaults(func=cmd_seed_poison)
    return p


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())

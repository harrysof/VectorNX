#!/usr/bin/env python3
"""Summarise VectorNX perf.csv captures.

Usage:
  python tools/perf_report.py sdmc:/switch/vector/perf.csv
  python tools/perf_report.py perf.csv --warmup 600 --frames 3000

The harness starts a capture when L+R+StickL is held for 30 frames. A capture
auto-flushes 3600 frames later. The default analysis discards the first 600
frames (level load / shader warm-up) and reports the following 3000.

Pure stdlib; no numpy.
"""
from __future__ import annotations

import argparse
import csv
import math
import os
import statistics
import sys
from collections import defaultdict


def fnum(v):
    if v is None or v == "" or v == "-":
        return None
    try:
        return float(v)
    except ValueError:
        return None


def pct(values, p):
    if not values:
        return None
    s = sorted(values)
    # nearest-rank, same convention as the C summary
    k = max(0, min(len(s) - 1, (len(s) * p) // 100))
    return s[k]


def load(path):
    groups = defaultdict(list)
    with open(path, newline="", encoding="utf-8", errors="replace") as f:
        r = csv.DictReader(f)
        required = {"frame", "capture", "cap_frame", "total_ms", "render_ms"}
        if not required.issubset(r.fieldnames or []):
            raise SystemExit(f"{path}: not a VectorNX perf.csv (columns: {r.fieldnames})")
        for row in r:
            groups[int(row["capture"])].append(row)
    return groups


def summarize(rows):
    total = [fnum(r["total_ms"]) for r in rows]
    total = [v for v in total if v is not None and v > 0]
    pre = [fnum(r.get("pre_ms")) for r in rows]
    pre = [v for v in pre if v is not None]
    render = [fnum(r["render_ms"]) for r in rows]
    render = [v for v in render if v is not None]
    maincpu = [fnum(r.get("main_cpu_ms")) for r in rows]
    maincpu = [v for v in maincpu if v is not None]
    swap = [fnum(r.get("swap_ms")) for r in rows]
    swap = [v for v in swap if v is not None]
    gpu = [fnum(r.get("gpu_ms")) for r in rows]
    gpu = [v for v in gpu if v is not None]
    if not total:
        return None
    n = len(total)
    avg = statistics.mean(total)
    audio = []
    fmod = []
    for r in rows:
        try:
            audio.append(int(r.get("audio_cb") or 0))
        except ValueError:
            audio.append(0)
        try:
            fmod.append(int(r.get("fmod_cb") or 0))
        except ValueError:
            fmod.append(0)
    audio_cpu = [fnum(r.get("audio_cpu_ms")) for r in rows]
    fmod_cpu = [fnum(r.get("fmod_cpu_ms")) for r in rows]
    frames_cb = sum(1 for a, b in zip(audio, audio[1:]) if b != a)
    frames_fmod = sum(1 for a, b in zip(fmod, fmod[1:]) if b != a)
    slow_cb = 0
    slow_fmod = 0
    slow_audio_cpu = []
    slow_fmod_cpu = []
    for i in range(1, len(rows)):
        if (fnum(rows[i]["total_ms"]) or 0) > 16.7:
            if audio[i] != audio[i - 1]:
                slow_cb += 1
            if fmod[i] != fmod[i - 1]:
                slow_fmod += 1
            if audio_cpu[i] is not None:
                slow_audio_cpu.append(audio_cpu[i])
            if fmod_cpu[i] is not None:
                slow_fmod_cpu.append(fmod_cpu[i])
    return {
        "n": n,
        "avg_ms": avg,
        "avg_fps": 1000.0 / avg if avg else 0.0,
        "p50": pct(total, 50),
        "p95": pct(total, 95),
        "p99": pct(total, 99),
        "max": max(total),
        "over16": sum(1 for v in total if v > 16.7) * 1000.0 / n,
        "over33": sum(1 for v in total if v > 33.3) * 1000.0 / n,
        "over50": sum(1 for v in total if v > 50.0) * 1000.0 / n,
        "pre_p50": pct(pre, 50),
        "pre_p95": pct(pre, 95),
        "render_p50": pct(render, 50),
        "render_p95": pct(render, 95),
        "render_max": max(render) if render else None,
        "maincpu_p50": pct(maincpu, 50),
        "maincpu_p95": pct(maincpu, 95),
        "swap_p50": pct(swap, 50),
        "swap_p95": pct(swap, 95),
        "swap_n": len(swap),
        "gpu_p50": pct(gpu, 50),
        "gpu_p95": pct(gpu, 95),
        "gpu_n": len(gpu),
        "frames_cb": frames_cb,
        "slow_cb": slow_cb,
        "frames_fmod": frames_fmod,
        "slow_fmod": slow_fmod,
        "slow_audio_cpu": med(slow_audio_cpu),
        "slow_fmod_cpu": med(slow_fmod_cpu),
        "rows": rows,
        "total": total,
    }


def bucket(total):
    edges = [(16.7, 20.0), (20.0, 25.0), (25.0, 33.4), (33.4, 40.0),
             (40.0, 50.0), (50.0, math.inf)]
    out = [0] * len(edges)
    for v in total:
        if v < 16.7:
            continue
        for i, (lo, hi) in enumerate(edges):
            if lo <= v < hi:
                out[i] += 1
                break
    return out


def med(vals):
    vals = [v for v in vals if v is not None]
    return statistics.median(vals) if vals else None


def verdict(s):
    """Apply the STEP-3 classification rules to one capture."""
    slow = [r for r in s["rows"] if (fnum(r["total_ms"]) or 0) > 16.7]
    if not slow:
        return "clean: no frame > 16.7 ms"
    gpu = [fnum(r.get("gpu_ms")) for r in slow]
    swap = [fnum(r.get("swap_ms")) for r in slow]
    render = [fnum(r["render_ms"]) for r in slow]
    maincpu = [fnum(r.get("main_cpu_ms")) for r in slow]
    slow_total = [fnum(r["total_ms"]) for r in slow]
    g, sw, rd, mc = med(gpu), med(swap), med(render), med(maincpu)
    st = med(slow_total)
    if g is not None and g > 14.0:
        return f"GPU-bound on slow frames (median GPU {g:.1f} ms)"
    if sw is not None and sw < 1.0 and st is not None and st > 16.7:
        if mc is not None and mc < st * 0.8:
            return (f"CPU/scheduling-bound: swap ~0, main thread used only "
                    f"{mc:.1f} of {st:.1f} ms -> descheduled/blocked")
        return (f"CPU-bound: swap ~0 ms, slow frames {st:.1f} ms "
                f"(median main CPU {mc:.1f} ms)" if mc is not None else
                "CPU/scheduling-bound: swap ~0 ms")
    if sw is not None and sw > 8.0:
        return f"swap/present-bound (median swap {sw:.1f} ms)"
    if rd is not None and rd < 16.7 and (g is None or g < 14.0):
        return ("under both CPU and GPU budgets but still late: pacing/jitter "
                f"(median swap {sw if sw is not None else -1:.1f} ms)")
    return "mixed: inspect CSV/threads"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", help="perf.csv copied from the SD card")
    ap.add_argument("--warmup", type=int, default=600,
                    help="discard this many frames at the start of each capture (default 600)")
    ap.add_argument("--frames", type=int, default=3000,
                    help="measured frames after warm-up; 0 = all (default 3000)")
    ap.add_argument("--min-frames", type=int, default=300,
                    help="skip captures shorter than this (default 300)")
    ap.add_argument("--all", action="store_true", help="ignore warm-up/frame window")
    ap.add_argument("--threads", default=None,
                    help="perf_threads.csv (default: next to perf.csv)")
    ap.add_argument("--capture", type=int, action="append",
                    help="only analyse this capture id (repeatable)")
    args = ap.parse_args()

    groups = load(args.csv)
    summaries = []
    for cap in sorted(groups):
        if args.capture and cap not in args.capture:
            continue
        rows = groups[cap]
        if args.all:
            sel = rows
        else:
            sel = []
            for r in rows:
                cf = int(r["cap_frame"])
                if cf < args.warmup:
                    continue
                if args.frames and cf >= args.warmup + args.frames:
                    continue
                sel.append(r)
        if len(sel) < args.min_frames:
            continue
        s = summarize(sel)
        if s:
            s["capture"] = cap
            summaries.append(s)

    if not summaries:
        raise SystemExit("no capture had enough frames; check --warmup/--frames/--min-frames")

    print(f"{'run':>4} {'n':>5} {'avg ms':>7} {'fps':>6} {'p50':>6} {'p95':>6} "
          f"{'p99':>6} {'max':>6} {'>16.7':>7} {'>33.3':>7} {'>50':>6}")
    for s in summaries:
        print(f"{s['capture']:>4} {s['n']:>5} {s['avg_ms']:>7.2f} {s['avg_fps']:>6.1f} "
              f"{s['p50']:>6.2f} {s['p95']:>6.2f} {s['p99']:>6.2f} {s['max']:>6.2f} "
              f"{s['over16']:>7.1f} {s['over33']:>7.1f} {s['over50']:>6.1f}")

    print("\nPer-run side channels (median / p95, ms):")
    for s in summaries:
        g = f"{s['gpu_p50']:.2f}/{s['gpu_p95']:.2f} (n={s['gpu_n']})" if s['gpu_p50'] is not None else "n/a"
        sw = f"{s['swap_p50']:.2f}/{s['swap_p95']:.2f} (n={s['swap_n']})" if s['swap_p50'] is not None else "n/a"
        p = f"{s['pre_p50']:.2f}/{s['pre_p95']:.2f}" if s['pre_p50'] is not None else "n/a"
        r = f"{s['render_p50']:.2f}/{s['render_p95']:.2f}" if s['render_p50'] is not None else "n/a"
        print(f"  run {s['capture']}: pre {p}  render {r}  swap {sw}  gpu {g}")

    print("\nSlow-frame buckets (16.7-20 / 20-25 / 25-33.3 / 33.3-40 / 40-50 / >50):")
    for s in summaries:
        b = bucket(s["total"])
        print(f"  run {s['capture']}: " + " / ".join(str(x) for x in b))
        nslow = sum(1 for v in s["total"] if v > 16.7)
        ac = f"{s['slow_audio_cpu']:.2f} ms" if s['slow_audio_cpu'] is not None else "n/a"
        fc = f"{s['slow_fmod_cpu']:.2f} ms" if s['slow_fmod_cpu'] is not None else "n/a"
        print(f"    SDL audio cb in {s['frames_cb']} frames; "
              f"{s['slow_cb']}/{nslow} slow frames had one (median CPU {ac})")
        print(f"    FMOD cb in {s['frames_fmod']} frames; "
              f"{s['slow_fmod']}/{nslow} slow frames had one (median CPU {fc})")

    print("\nClassification:")
    for s in summaries:
        print(f"  run {s['capture']}: {verdict(s)}")

    if len(summaries) >= 2:
        avgs = [s["avg_ms"] for s in summaries]
        p95s = [s["p95"] for s in summaries]
        p99s = [s["p99"] for s in summaries]
        print("\nRun-to-run variance (population stddev):")
        print(f"  avg: mean {statistics.mean(avgs):.3f} ms  sd {statistics.pstdev(avgs):.3f} ms  "
              f"range {min(avgs):.3f}-{max(avgs):.3f}")
        print(f"  p95: mean {statistics.mean(p95s):.3f} ms  sd {statistics.pstdev(p95s):.3f} ms")
        print(f"  p99: mean {statistics.mean(p99s):.3f} ms  sd {statistics.pstdev(p99s):.3f} ms")
        print("  A change smaller than ~2x the sd is noise with 3 runs.")
    else:
        print("\nOnly one usable capture; run the protocol 3 times for variance.")

    tpath = args.threads or os.path.join(os.path.dirname(os.path.abspath(args.csv)),
                                         "perf_threads.csv")
    if os.path.exists(tpath):
        cpu = defaultdict(list)
        prio = {}
        with open(tpath, newline="", encoding="utf-8", errors="replace") as f:
            for row in csv.DictReader(f):
                v = fnum(row.get("cpu_pct"))
                key = (row.get("name", "?"), row.get("tid", "?"))
                if v is not None:
                    cpu[key].append(v)
                    if row.get("priority") is not None:
                        prio[key] = row.get("priority")
        if cpu:
            print("\nPer-thread CPU (average of 1 s samples, top 10):")
            ranked = sorted(cpu.items(), key=lambda kv: statistics.mean(kv[1]), reverse=True)
            for (name, tid), vals in ranked[:10]:
                p = f" prio={prio[(name, tid)]}" if (name, tid) in prio else ""
                print(f"  {name:<20} tid={tid:<12} avg={statistics.mean(vals):5.1f}%  "
                      f"max={max(vals):5.1f}%  n={len(vals)}{p}")
            print("  Note: the audio thread and engine workers are sampled at 1 Hz; "
                  "a 2-4 ms preemption spike can hide inside a 1 s average.")


if __name__ == "__main__":
    main()

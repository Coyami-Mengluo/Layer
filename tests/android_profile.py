"""Summarize LayerPerf and SurfaceFlinger samples on the phone's monotonic clock.

The prefix identifies .ns (start, input end and capture end in ns), .perf
(raw LayerPerf messages) and .sf (SurfaceFlinger latency snapshots). Use
--drag for a fixed-duration swipe, otherwise measure the whole observation.
"""
import argparse
import csv
import json
import statistics
from pathlib import Path

from android_frames import parse


def samples(lines):
    for line in lines:
        if line.startswith("endNs="):
            yield {k: int(v) for k, v in (item.split("=", 1) for item in line.split())}


def read(prefix, drag):
    def lines(ext):
        return Path(str(prefix) + ext).read_text("utf-8").splitlines()

    start, input_end, finish = map(int, lines(".ns"))
    if not start < input_end <= finish:
        raise ValueError("Invalid capture times")
    stop = input_end if drag else finish
    trace = lines(".sf")
    if "lost-focus" in trace:
        raise ValueError("Layer left the foreground")
    # Only take complete seconds. Never attribute an idle lead-in to a drag.
    rows = [r for r in samples(lines(".perf"))
            if start <= r["endNs"] - r["spanNs"] and r["endNs"] <= stop]
    if not rows or any(a["endNs"] != b["endNs"] - b["spanNs"] for a, b in zip(rows, rows[1:])):
        raise ValueError("Missing or discontinuous LayerPerf samples")
    if any(r["online"] != rows[0]["online"] or r["spanNs"] > 1_200_000_000 for r in rows):
        raise ValueError("CPU topology changed or VM stalled inside a sample, inspect raw record")
    frames = parse(trace)
    shown = sorted(t for t, (wanted, _, _) in frames.items() if start <= wanted <= t <= stop)
    reliable = "screen-off" not in trace and len(shown) >= 2
    ready = sorted(t for t in parse(trace, ready_times=True) if start <= t <= stop)
    def total(key):
        return sum(r[key] for r in rows)

    span = total("spanNs")
    counts = {k: total(k) for k in (
        "rounds", "parallel", "long", "small", "timerClip", "limited", "serialize",
        "nativeLinks", "parallelLinks", "draws", "glErrors", "graphicsErrors", "readbacks",
        "readbackBytes", "queued", "handoffs", "grouped", "fenced", "displays", "resizes",
        "fboChanges", "flushes", "faults", "calls", "cap", "early")}
    for k in ("extraTicks", "reads3d", "small3d", "readPixels3d", "scanReads", "prefetch",
              "bgra", "bgrx", "rgba", "rgbx", "sameImage", "turnProbes", "turnHits", "crossRuns"):
        if k in rows[0]:
            counts[k] = total(k)
    timing = {k[:-2] + "MsSec": round(1000 * total(k) / span, 3) for k in (
        "runNs", "glNs", "handoffNs", "waitNs", "groupNs", "fenceNs", "displayNs",
        "reserveNs", "parkNs", "parallelNs")}
    def ratio(n, d, scale=1):
        return round(n * scale / d, 4) if d else None

    gaps = [(b - a) / 1e6 for a, b in zip(shown, shown[1:])]
    summary = dict(online=rows[0]["online"], elapsed=round((stop-start)/1e9, 3),
                   seconds=round(span/1e9, 3), ready=len(ready),
                   samples=len(shown) if reliable else None,
                   surfaceFPS=ratio(len(shown)-1, shown[-1]-shown[0], 1e9) if reliable else None,
                   windowFPS=ratio(len(shown), stop-start, 1e9) if reliable else None,
                   gapMs=round(max(gaps), 1) if reliable else None,
                   medianMs=round(statistics.median(gaps), 1) if reliable else None,
                   mips=ratio(total("retired"), span, 1000),
                   guestMsSec=ratio(total("ticks"), span, 1e12/19090912),
                   touchSec=ratio(total("touch"), span, 1e9),
                   jitPct=ratio(total("jit"), total("retired"), 100),
                   parallelPct=ratio(total("parallelSteps"), total("retired"), 100),
                   linkPct=ratio(total("nativeLinks"), total("blocks"), 100),
                   avgBudget=ratio(total("budget"), total("calls")),
                   avgLanes=ratio(total("lanes"), total("rounds")),
                   avgSlice=ratio(total("offered"), total("lanes")),
                   frameWorkMs=ratio(total("glNs"), total("displays"), 1e-6),
                   **counts, **timing)
    for row in rows:
        end = row["endNs"]
        row["presented"] = (sum(end-row["spanNs"] < t <= end for t in shown)
                            if reliable else None)
        row["offsetNs"] = end-start
        del row["endNs"]
    return summary, rows, [t-start for t in shown] if reliable else []


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("prefix", type=Path)
    ap.add_argument("--drag", action="store_true")
    ap.add_argument("--csv", type=Path)
    opts = ap.parse_args()
    summary, rows, times = read(opts.prefix, opts.drag)
    print(json.dumps(summary, ensure_ascii=False))
    if opts.csv:
        with opts.csv.open("w", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
        with opts.csv.with_suffix(".frames.csv").open("w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["present_offset_ns"])
            w.writerows((t,) for t in times)


if __name__ == "__main__":
    main()

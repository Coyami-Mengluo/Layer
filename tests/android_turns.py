"""Compare two-vCPU rotating desktop runs, with genuine display timestamps.

Example: python tests/android_turns.py --drag drag1a drag1b --save pair.json
         python tests/android_turns.py zoom1 zoom2
"""
import argparse
import json
import math
from pathlib import Path

from android_profile import read


def cpu(rows):
    if not rows:
        return None
    def total(key):
        return sum(r[key] for r in rows)

    def ratio(a, b, scale):
        return round(total(a) * scale / total(b), 4) if total(b) else None

    result = dict(seconds=round(total("spanNs") / 1e9, 4), retired=total("retired"),
                  mips=ratio("retired", "spanNs", 1000), jitPct=ratio("jit", "retired", 100),
                  linkPct=ratio("nativeLinks", "blocks", 100), blocks=total("blocks"),
                  links=total("nativeLinks"), touchSec=ratio("touch", "spanNs", 1e9),
                  guestMsSec=ratio("ticks", "spanNs", 1e12 / 19090912),
                  reads3d=total("reads3d"), draws=total("draws"), glErrors=total("glErrors"),
                  graphicsErrors=total("graphicsErrors"), readbacks=total("readbacks"),
                  faults=total("faults"), compiled=total("compiled"))
    if "turnProbes" in rows[0]:
        result.update(probes=total("turnProbes"), hits=total("turnHits"),
                      hitPct=ratio("turnHits", "turnProbes", 100), crossRuns=total("crossRuns"))
    return result


def summarize(prefixes, drag):
    periods, runs, gaps = [], [], []
    duration, count, active = 0, 0, 0
    modes = set()
    paths = [p.resolve() for p in prefixes]
    if not paths or len(set(paths)) != len(paths):
        raise ValueError("Supply distinct captures")
    for p in paths:
        summary, rows, timestamps = read(p, drag)
        if not timestamps:
            raise ValueError(f"{p.name} has no reliable display timestamps")
        for r in rows:
            if (r["online"] != 2 or r["turns"] != 1 or r["parallel"] or r["parallelSteps"]
                    or r["moveMs"] != 108 or r["boost"] or r["extraTicks"]):
                raise ValueError(f"{p.name} was not in unboosted two-vCPU rotation")
            modes.add(r.get("fastTurns"))
        if len(modes) != 1:
            raise ValueError("Do not combine different rotation configurations")
        periods.extend(rows)
        info = dict(run=p.name, **cpu(rows))
        pairs = list(zip(timestamps, timestamps[1:]))
        if drag:
            if not info["touchSec"]:
                raise ValueError(f"{p.name} contains no delivered motion")
            gaps.extend(b-a for a, b in pairs)
            active += timestamps[-1] - timestamps[0]
            start, end, _ = map(int, p.with_suffix(".ns").read_text().split())
            duration += end - start
            count += len(timestamps)
            info.update(frames=summary["samples"], fps=summary["surfaceFPS"],
                        fullFps=summary["windowFPS"], worstMs=summary["gapMs"])
        else:
            info["busy"] = cpu([r for r in rows if r["reads3d"] >= 64])
            # Include idle gaps explicitly. A long idle gap after the redraw
            # cannot be interpreted as a stall without checking its counters.
            info["gaps"] = [
                dict(start=round(a/1e9, 4), end=round(b/1e9, 4), seconds=round((b-a)/1e9, 4),
                     inside=cpu([r for r in rows if a <= r["offsetNs"]-r["spanNs"]
                                 and r["offsetNs"] <= b]))
                for a, b in pairs if b-a >= 1_000_000_000]
        runs.append(info)
    out = dict(fastTurns=modes.pop(), runs=runs, all=cpu(periods))
    if drag:
        gaps.sort()
        out.update(frames=count, activeFps=round(len(gaps)*1e9/active, 4),
                   fullFps=round(count*1e9/duration, 4),
                   p95Ms=round(gaps[math.ceil(.95*len(gaps))-1]/1e6, 3))
    else:
        out["busy"] = cpu([r for r in periods if r["reads3d"] >= 64])
    return out


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", nargs="+", type=Path)
    parser.add_argument("--drag", action="store_true")
    parser.add_argument("--save", type=Path)
    args = parser.parse_args()
    report = summarize(args.prefix, args.drag)
    if args.save:
        args.save.write_text(json.dumps(report, indent=2)+"\n", encoding="utf-8")
    print(json.dumps({k:v for k,v in report.items() if k!="runs"}))

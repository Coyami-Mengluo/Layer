"""Merge Android CPU profile samples by exact monotonic interval.

Only accepts sequential two-vCPU records. See PROFILING.md.
"""
import argparse
import csv
import json
from collections import Counter, defaultdict
from pathlib import Path

import android_profile


def opcode(index):
    # Match the decoder's map and mandatory prefix, not raw guest bytes.
    bank, op = divmod(index, 256)
    mapping, pp = divmod(bank, 4)
    if mapping == 4 or not (0 <= mapping <= 7):
        raise ValueError("Invalid opcode bank")
    return (("VEX " if mapping > 4 else "") + ("", "66 ", "F3 ", "F2 ")[pp]
            + ("", "0F ", "0F 38 ", "0F 3A ")[mapping & 3] + f"{op:02X}")


def collect(prefix, busy=False, cpu_only=False):
    path = Path(prefix)
    info, periods, presented = android_profile.read(path, path.name.startswith("drag"))
    if not presented and not cpu_only:
        raise ValueError(f"Display timestamps missing in {path.name}")
    start = int(path.with_suffix(".ns").read_text().splitlines()[0])
    data, parts = {}, defaultdict(dict)
    for row in android_profile.samples(path.with_suffix(".cpu").read_text().splitlines()):
        end = row.pop("endNs")
        if end < start:
            continue
        if "part" in row:
            i = row.pop("part")
            if i in parts[end]:
                raise ValueError("Duplicate opcode bucket")
            parts[end][i] = row
        else:
            if end in data:
                raise ValueError("Duplicate sample")
            data[end] = row
    records = []
    for r in periods:
        if busy and r["reads3d"] < 64:
            continue
        if r["online"] != 2 or r["turns"] != 1 or r["parallel"] or r["moveMs"] != 108 or r["boost"]:
            raise ValueError(f"{path.name} is not in two-vCPU rotation without clock boost")
        end = start + r["offsetNs"]
        if end not in data:
            raise ValueError(f"Missing CPU data at {end}")
        p = data[end]
        if set(parts[end]) != set(range(p["parts"])):
            raise ValueError("Truncated LayerOps record")
        hist = {}
        for chunk in parts[end].values():
            for k, v in chunk.items():
                if not k.startswith("o") or k in hist:
                    raise ValueError("Bad opcode item")
                hist[k] = v
        if sum(hist.values()) > p["slow"] or p["prefix"] > r["jit"]:
            raise ValueError("Duplicated instruction")
        accounted = r["jit"] + p["cached"] + p["slow"] + p["direct"]
        if accounted != r["retired"]:
            raise ValueError(f"{path.name} instruction mismatch {accounted} vs {r['retired']}")
        base = {k:r[k] for k in ("spanNs", "offsetNs", "retired", "jit", "blocks", "compiled",
                                 "nativeLinks", "reads3d", "draws", "runNs")}
        for k in ("fastTurns","turnProbes","turnHits","crossRuns"):
            if k in r:
                base[k]=r[k]
        if not cpu_only:
            base["presented"] = r["presented"]
        records.append((dict(run=path.name, **base, **p), hist))
    if not records:
        raise ValueError(f"No complete matching seconds in {path.name}")
    return records


def summarize(records):
    if len({row.get("fastTurns") for row, _ in records}) != 1:
        raise ValueError("Do not pool different rotation configurations")
    sums, hist = Counter(), Counter()
    for r, h in records:
        sums.update({k:v for k,v in r.items() if k not in ("run","offsetNs","parts")})
        hist.update(h)
    n = sums["retired"]
    def pct(x, total=n):
        return round(100*x/total, 4) if total else None
    phases = Counter({k[2:]:v for k,v in sums.items() if k.startswith("s_")})
    sample_count = sum(phases.values())
    if not sample_count or not n:
        raise ValueError("No samples")
    paths = dict(full=sums["jit"]-sums["prefix"], prefix=sums["prefix"],
                 direct=sums["direct"], cached=sums["cached"], slow=sums["slow"])
    causes = ("other", "tlb", "alignment", "codeStore", "crossPage", "exclusive", "reserved6", "reserved7")
    exits = {k:sums["exit"+str(i)] for i,k in enumerate(causes)}
    keys = ("calls", "blocks", "nativeLinks", "compiled", "attempts", "verified", "changed",
            "cold", "refused", "rejects", "expired", "seals", "pages", "fetchMiss", "cacheDecode",
            "walks", "flushes", "cr3", "faults", "throwNs", "io", "irq", "reads3d")
    if "turnProbes" in sums:
        keys+=("turnProbes","turnHits","crossRuns")
    return dict(seconds=round(sums["spanNs"]/1e9,3), retired=n,
                mips=round(1000*n/sums["spanNs"],3),
                instructions_per_call=round(sums["jit"]/max(1,sums["calls"]),3),
                instructions=paths, percentages={k:pct(v) for k,v in paths.items()},
                guard_events=exits, counts={k:sums[k] for k in keys},
                samples=sample_count, phase_pct={k:pct(v,sample_count) for k,v in phases.most_common()},
                missing_ops=sums["slow"]-sum(hist.values()),
                top20=[(opcode(int(k[1:])),v,pct(v,sums["slow"])) for k,v in hist.most_common(20)])


def save(prefix, records, report):
    with Path(str(prefix)+".json").open("w", encoding="utf-8") as f:
        json.dump(report, f, indent=2)
    with Path(str(prefix)+".csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(records[0][0]))
        w.writeheader()
        w.writerows(r for r,_ in records)
    with Path(str(prefix)+".ops.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["run","offsetNs","opcode","count"])
        for r,h in records:
            for k,v in h.items():
                w.writerow([r["run"],r["offsetNs"],opcode(int(k[1:])),v])


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("prefix", nargs="+", type=Path)
    ap.add_argument("--busy", action="store_true", help="Restrict to >=64 reads3d per sample")
    ap.add_argument("--save", type=Path)
    ap.add_argument("--cpu-only", action="store_true", help="Permit no presentation timestamps and omit frame counts")
    args = ap.parse_args()
    rows = [r for p in args.prefix for r in collect(p,args.busy,args.cpu_only)]
    report = summarize(rows)
    if args.save:
        save(args.save, rows, report)
    print(json.dumps(report))

"""Read timed presentations for Layer only. Run a continuously animated VM first."""

import argparse
import csv
import math
import re
import shlex
import statistics
import subprocess
import time
from pathlib import Path

PACKAGES = {
    "release": "dev.layer.vm",
    "phone-base": "dev.layer.vm.perfa",
    "phone-tuned": "dev.layer.vm.perftuned",
    "baseline": "dev.layer.vm.mobilebase",
    "optimized": "dev.layer.vm.mobiletest",
}


def surface_pattern(variant):
    # The application IDs differ, but the Java class and JNI namespace do not.
    component = re.escape(PACKAGES[variant] + "/dev.layer.vm.ConsoleActivity")
    return re.compile(
        rf"SurfaceView(?:\[[^\]'\r\n]*\])? - {component}#\d+"
        rf"|(?:[0-9a-fA-F]+ )?SurfaceView\[{component}\](?:\(BLAST\))?#\d+"
    )


def surface_names(lines, pattern):
    # Android 17's --list wraps the real name in compositor state. --latency
    # accepts the inner name, including the optional hex SurfaceView ID only.
    wrapper = re.compile(r"RequestedLayerState\{([^{}\r\n]+?#\d+)(?: [a-zA-Z]+=-?\d+)*\}")
    for line in lines:
        value = line.strip()
        m = wrapper.fullmatch(value)
        name = m.group(1) if m else value
        if pattern.fullmatch(name):
            yield name


def parse(lines, *, ready_times=False):
    frames = {}
    for line in lines:
        cols = line.split()
        if len(cols) != 3 or not all(x.isdecimal() for x in cols):
            continue
        wanted, present, ready = map(int, cols)
        # Some mirrored / screen-off devices repeat one old presentation
        # time while buffers continue to arrive. Never silently substitute
        # producer times for physical presentations.
        stamp = ready if ready_times else present
        if 0 < stamp < 2**63 - 1:
            frames[stamp] = (wanted, present, ready)
    return frames


def describe(times, *, ready_times=False):
    times = sorted(set(times))
    if len(times)<2:
        raise ValueError("No valid presentation interval")
    intervals=sorted((y-x)/1e6 for x,y in zip(times,times[1:]))
    n=len(intervals)
    duration=(times[-1]-times[0])/1e9
    quantile=lambda p: intervals[math.ceil(n*p)-1]
    units = "buffers/s (ready only, NOT display FPS)" if ready_times else "fps"
    return (f"{n} intervals in {duration:.3f} s, {n/duration:.2f} {units}, "
            f"median {statistics.median(intervals):.2f} ms, p95 {quantile(.95):.2f} ms, "
            f"p99 {quantile(.99):.2f} ms, max {intervals[-1]:.2f} ms, "
            f"{sum(dt>25 for dt in intervals)} over 25 ms")


def sustained(frames, elapsed):
    # A single stale stamp from before the display woke up must not inflate
    # the active span. Use only the samples collected during this run.
    return len(frames)>1 and .9*elapsed*1e9 <= max(frames)-min(frames) <= 1.1*elapsed*1e9


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb",default="adb")
    parser.add_argument("--serial",required=True)
    parser.add_argument("--variant", choices=PACKAGES, default="release",
                        help="Select one Layer package; never combine A/B frames")
    parser.add_argument("--port",type=int,default=5037)
    parser.add_argument("--seconds",type=int,default=30)
    parser.add_argument("--csv",type=Path)
    parser.add_argument("--ready", action="store_true",
                        help="Measure buffer-ready intervals only, never actual display FPS")
    args=parser.parse_args()
    if not 3<=args.seconds<=600 or not 0<args.port<65536:
        parser.error("Expected 3..600 seconds and a valid local port")

    def sf(option):
        cmd=[args.adb,"-P",str(args.port),"-s",args.serial,"shell","dumpsys SurfaceFlinger "+option]
        return subprocess.check_output(cmd,timeout=10).decode("utf-8","replace").splitlines()

    def sample(layer):
        return parse(sf("--latency '"+layer+"'"), ready_times=args.ready)

    pattern = surface_pattern(args.variant)
    # Filter at source: no unrelated package names in the capture.
    package = shlex.quote(PACKAGES[args.variant] + "/")
    surfaces = list(surface_names(sf("--list | grep -F " + package + " || true"), pattern))
    latest,layer=max(((max(sample(s),default=0),s) for s in surfaces),default=(0,None))
    if not latest:
        raise SystemExit(f"No {PACKAGES[args.variant]} SurfaceView times. Keep the animation visible and screen on.")
    frames={}
    first=previous=latest
    begin=time.monotonic()
    while time.monotonic()-begin<args.seconds:
        time.sleep(min(.65,max(0,args.seconds-time.monotonic()+begin)))
        entries=sample(layer)
        if not entries or previous not in entries:
            raise SystemExit("Lost the surface or missed a sample window. Repeat on a stable display.")
        previous=max(entries)
        frames.update((t,x) for t,x in entries.items() if t>first)
    elapsed=time.monotonic()-begin
    print(f"{layer}, sampled {elapsed:.3f} wall seconds")
    if args.csv:
        with args.csv.open("x",newline="",encoding="utf-8") as f:
            writer=csv.writer(f)
            writer.writerow(["desired_ns","present_ns","ready_ns"])
            writer.writerows(frames[t] for t in sorted(frames))
    if len(frames)<2:
        raise SystemExit("No continuous animation")
    if not sustained(frames, elapsed):
        raise SystemExit("Insufficient active time or stale display timestamps")
    print(describe(frames, ready_times=args.ready))


if __name__=="__main__":
    main()

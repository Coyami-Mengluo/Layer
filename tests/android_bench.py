"""Cross-build and compare two Layer revisions on one authorized ARM64 phone.

No APK, root, affinity change, download or pre-existing image directory on the
phone is needed. Add --probes for synthetic guest CPU, graphics and disk tests.
For boot tests use only the unmodified Alpine virt 3.24.4 test ISOs listed
in docs/BUILD.md. The boot workload checks serial shell output, not desktop FPS.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
import hashlib
import io
import json
import os
from pathlib import Path
import re
import secrets
import shlex
import statistics
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / folder) for folder in ("tests", "tools", "guest")]
import build
import check

ISOS = {
    "x86_64": "157d353f8e54252cad2d9812a0d56bb7fa2231fc154a110e1d180d7480ef8b4f",
    "aarch64": "cf88d8ba67389d20d9ed307366b52e487c15d7d3ee3233b62b95f709daa1d430",
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def revision(value):
    if value != "HEAD" and not re.fullmatch("[a-fA-F0-9]{7,40}", value):
        raise ValueError("Use a local Git commit hash, or HEAD")
    return subprocess.check_output(
        ["git", "rev-parse", "--verify", value + "^{commit}"], cwd=ROOT, text=True
    ).strip()


PROBES = {"cpu": "mobile_cpu", "armloop": "mobile_arm", "gfx": "mobile_graphics", "disk": "storage"}
FIXTURES = ("base.raw", "base.qcow2", "packed.qcow2", "broken.qcow2", "small.qcow2", "target.raw")


def compile_engine(dst, commit, tag, tool, jobs, probes=False):
    # Avoid a checkout/reset or uncommitted local edits changing one side.
    source = dst / tag
    source.mkdir()
    archive = subprocess.check_output(
        ["git", "archive", "--format=zip", commit, "engine"], cwd=ROOT
    )
    with zipfile.ZipFile(io.BytesIO(archive)) as z:
        for info in z.infolist():
            if not info.is_dir() and re.fullmatch(r"engine/[a-zA-Z0-9_]+\.(h|cpp)", info.filename):
                (source / Path(info.filename).name).write_bytes(z.read(info))
    common = [
        tool / ("clang++" + build.EXE), "--target=aarch64-linux-android29", "-std=c++20",
        "-O3", "-flto=thin", "-fstack-protector-strong", "-D_FORTIFY_SOURCE=2", "-I", source,
    ]

    def unit(path):
        obj = source / (path.name + ".o")
        subprocess.run([*common, "-fPIC", "-fvisibility=hidden", "-ffunction-sections",
                        "-fdata-sections", "-fno-ident", "-c", path, "-o", obj], check=True)
        return obj

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        objects = list(pool.map(unit, sorted(source.glob("*.cpp"))))
    files = []
    targets = {"speed": "tests/speed.cpp", "runner": "tools/runner.cpp"}
    if probes:
        targets.update({k: f"tests/{v}.cpp" for k, v in PROBES.items()})
    for name, main in targets.items():
        exe = dst / (name + "-" + tag)
        subprocess.run([*common, "-fPIE", "-pie", "-static-libstdc++", "-Wl,--gc-sections",
                        "-Wl,-z,max-page-size=16384", "-Wl,-s", ROOT / main, *objects,
                        "-ldl", "-landroid", "-o", exe], check=True)
        files.append(exe)
    return files


def arguments(tag, case):
    if case == "speed":
        return ["./speed-" + tag, "directSpeed.bin"]
    if case in PROBES:
        options = {"cpu": ["direct64.bin"], "disk": ["--benchmark"]}
        return ["./" + case + "-" + tag, *options.get(case, [])]
    isa = "aarch64" if case.endswith("arm") else "x86_64"
    args = ["./runner-" + tag, isa + ".iso", "--ram", "512", "--jit"]
    if isa == "x86_64":
        args += ["--cores", case[-1]]
    if case.startswith("live"):
        args += ["--steps", "11000000000", "--upon", "login:", "--keys", "root\r",
                 "--upon", "localhost:~#", "--keys", "uname -m\recho Layer'Live'OK\r",
                 "--expect", "LayerLiveOK"]
    else:
        args += ["--cmd", "rdinit=/bin/sh", "--steps", "2600000000", "--upon", "~ #",
                 "--keys", "/bin/busybox uname -m\r/bin/busybox echo Layer'Boot'OK\r",
                 "--expect", "LayerBootOK"]
    return args


def metrics(case, output):
    if case == "speed":
        rows = re.findall(r"(\d+) vCPU.*?([\d.]+) MIPS, 8 checksums OK", output)
        if [n for n, _ in rows] != ["1", "2", "4", "8"]:
            raise RuntimeError("Missing SMP checksum")
        return {n + "cpu_MIPS": float(v) for n, v in rows}
    if case in PROBES:
        if case == "cpu":
            values = {name + "_MIPS": float(val) for name, val in re.findall(
                r"^(\S+) steps=\d+ seconds=\S+ MIPS=([\d.]+).*checksum=OK", output, re.M)}
            expected = {"single-hot_MIPS", "single-three-block_MIPS", "single-4MiB-alias_MIPS",
                        "parked-packed32_MIPS", "parked-movdqu_MIPS"}
        elif case == "armloop":
            values = {name + "_ns": float(val) for name, val in re.findall(
                r"^(ARM64-\S+) iterations=\d+ ns/iter=([\d.]+) checksum=OK", output, re.M)}
            expected = {"ARM64-LDR-B_ns", "ARM64-fault_ns"}
        elif case == "gfx":
            values = {"ring" + size + "_us": float(val) for size, val in re.findall(
                r"^ring=\s*(\d+) median=([\d.]+) us/request", output, re.M)}
            expected = {"ring1_us", "ring8_us", "ring32_us"}
        else:
            if "Storage checks passed" not in output:
                raise RuntimeError("Disk verification missing")
            values = {name + "-" + n + "_ns": float(val) for name, n, val in re.findall(
                r"^(\S+)\s+(?:read|write)\s+(\d+) clusters\s+\d+ ops:\s+([\d.]+) ns/op", output, re.M)}
            expected = {"base.raw-80_ns", "base.qcow2-80_ns", "packed.qcow2-16_ns",
                        "packed.qcow2-80_ns", "target.raw-80_ns"}
        if values.keys() != expected or any(value <= 0 for value in values.values()):
            raise RuntimeError("Incomplete phone result: " + case)
        return values
    token = "LayerLiveOK" if case.startswith("live") else "LayerBootOK"
    isa = "aarch64" if case.endswith("arm") else "x86_64"
    match = re.search(r"MATCH steps=(\d+) time=([\d.]+)s", output)
    if not match or token not in output or isa not in output:
        raise RuntimeError("Serial guest check failed: " + case)
    return {case + "_seconds": float(match[2])}


def measure(opts, work, sources, cases):
    prefix = [opts.adb, "-P", str(opts.port), "-s", opts.serial]

    def adb(*args, timeout=500):
        p = subprocess.run([*prefix, *args], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, timeout=timeout)
        result = p.stdout.decode("utf-8", "replace")
        if p.returncode:
            raise RuntimeError(result[-600:])
        return result

    if "arm64-v8a" not in adb("shell", "getprop ro.product.cpu.abilist"):
        raise RuntimeError("Expected an authorized ARM64 Android device")
    stage = "/data/local/tmp/layer-check-" + secrets.token_hex(8)
    frame = None
    adb("shell", "mkdir " + stage)
    sent = []
    rows = {"a": {}, "b": {}}

    def push(name):
        if not re.fullmatch(r"[a-zA-Z0-9_.-]+", name) or name in (".", ".."):
            raise ValueError(name)
        target = stage + "/" + name
        if target not in sent:
            sent.append(target)
        adb("push", sources[name], target)
        if not adb("shell", "sha256sum " + target).startswith(digest(sources[name])):
            raise RuntimeError("Copy did not match: " + name)
        if name.partition("-")[0] in ("runner", "speed", *PROBES):
            adb("shell", "chmod 700 " + target)

    try:
        for name in sources:
            if name not in FIXTURES:
                push(name)
        if "disk" in cases:
            sent.append(stage + "/changes.delta")
        for i, tag in enumerate(opts.order):
            for case in cases:
                raw = adb("shell", "dumpsys battery | grep temperature")
                battery = int(re.search(r"temperature:\s*(\d+)", raw)[1]) / 10
                if battery >= 40:
                    raise RuntimeError("Device too warm; stop and let it cool")
                cmd = "cd " + stage + " && " + shlex.join(arguments(tag, case))
                if case == "gfx":
                    cmd += " < tile-fixture.bin"
                if case == "disk":
                    # Each pass gets fresh, checksummed synthetic media. No user disk.
                    adb("shell", "rm", "-f", "--", stage + "/changes.delta")
                    for name in FIXTURES:
                        push(name)
                output = adb("shell", cmd)
                (work / f"{i}-{tag}-{case}.txt").write_text(output, encoding="utf-8")
                values = metrics(case, output)
                item = dict(iteration=i, tag=tag, case=case, battery_C=battery, **values)
                if case == "gfx":
                    match = re.search(r"frame FNV-1a=([0-9a-f]{16})\b", output)
                    if not match or (frame is not None and match[1] != frame):
                        raise RuntimeError("Missing or different GLES pixels")
                    frame = item["frame_fnv"] = match[1]
                with (work / "runs.jsonl").open("a", encoding="utf-8") as f:
                    f.write(json.dumps(item) + "\n")
                print(item, flush=True)
                for name, value in values.items():
                    rows[tag].setdefault(name, []).append(value)
        for name in rows["a"]:
            a, b = (statistics.median(rows[tag][name]) for tag in ("a", "b"))
            print(f"{name}: {a:.4g} -> {b:.4g} ({b / a - 1:+.2%})")
    finally:
        # Only the explicit test files pushed to the new random directory.
        for target in sent:
            adb("shell", "rm", "-f", "--", target, timeout=15)
        adb("shell", "rmdir", stage, timeout=15)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--base", default="bed9259")
    p.add_argument("--candidate", default="HEAD")
    p.add_argument("--adb", default="adb")
    p.add_argument("--port", type=int, default=5037)
    p.add_argument("--serial")
    p.add_argument("--x86_64", type=Path)
    p.add_argument("--aarch64", type=Path)
    p.add_argument("--full", action="store_true", help="Also log into Alpine Live")
    p.add_argument("--probes", action="store_true", help="Add CPU, ARM, GLES and synthetic storage probes")
    p.add_argument("--order", default="abba")
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--build-only", action="store_true")
    args = p.parse_args()
    if not args.build_only and not args.serial:
        p.error("Select a single previously authorized device with --serial")
    if not re.fullmatch("[ab]{2,16}", args.order) or set(args.order) != {"a", "b"}:
        p.error("Include both revisions in --order, e.g. abba")
    if not 1 <= args.jobs <= 12 or not 0 < args.port < 65536:
        p.error("Invalid job count or ADB port")
    inputs, cases = {}, ["speed"]
    if args.probes:
        cases.extend(PROBES)
    for isa in ISOS:
        path = getattr(args, isa)
        if path:
            if digest(path) != ISOS[isa]:
                p.error("Use the original Alpine virt 3.24.4 " + isa + " ISO")
            inputs[isa + ".iso"] = path
            for suffix in (["1", "2"] if isa == "x86_64" else ["arm"]):
                cases.append("arm" if suffix == "arm" else "boot" + suffix)
                if args.full:
                    cases.append("live" + suffix)
    tool = Path(os.environ["ANDROID_NDK"]).resolve() / "toolchains/llvm/prebuilt" / build.HOST / "bin"
    work = ROOT / "build" / ("phone-" + datetime.now().strftime("%Y%m%d-%H%M%S"))
    work.mkdir(parents=True, exist_ok=False)
    print(work, flush=True)
    revisions = {"a": revision(args.base), "b": revision(args.candidate)}
    for tag, commit in revisions.items():
        for exe in compile_engine(work, commit, tag, tool, args.jobs, args.probes):
            inputs[exe.name] = exe
    check.direct_kernel(work, tool, 64, "Speed")
    inputs["directSpeed.bin"] = work / "directSpeed.bin"
    if args.probes:
        import storage
        from tiles import scene
        check.direct_kernel(work, tool, 64)
        (work / "tile-fixture.bin").write_bytes(scene())
        storage.fixtures(work)
        for name in ("direct64.bin", "tile-fixture.bin", *FIXTURES):
            inputs[name] = work / name
    meta = dict(revisions=revisions, order=args.order, cases=cases,
                sha256={name: digest(path) for name, path in inputs.items()})
    (work / "manifest.json").write_text(json.dumps(meta, indent=2), encoding="utf-8")
    if not args.build_only:
        measure(args, work, inputs, cases)


if __name__ == "__main__":
    main()

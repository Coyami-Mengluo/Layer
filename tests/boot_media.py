"""Offline integration check for self-contained boot.img and Android-x86 paired media.

Only the exact published ISO bytes below are accepted. Images are never downloaded
or altered: the test generates fresh containers in a temporary working directory.
"""
import argparse
import subprocess
import tempfile
from pathlib import Path

from check import BUILD, EXE, digest, guest_test
from formats import android_boot, install_iso

# SHA-256 and byte extents (kernel, initramfs) of exact Alpine 3.24.4 virt releases.
ALPINE = {
    "x86_64": ("157d353f8e54252cad2d9812a0d56bb7fa2231fc154a110e1d180d7480ef8b4f",
               (55500800, 12649472), (15798272, 9845700), 3),
    "i686": ("cccf118b601128c81007b98260b9778be077c586c1fd12e04023cb975cc7f4a1",
             (41752576, 8102400), (15718400, 7773986), 1),
    "aarch64": ("cf88d8ba67389d20d9ed307366b52e487c15d7d3ee3233b62b95f709daa1d430",
                (81829888, 10412544), (50034688, 10167867), 0),
}
ANDROID = "f7eb8fc56f29ad5432335dc054183acf086c539f3990f0b6e9ff58bd6df4604e"


def member(src, start, size):
    src.seek(start)
    payload = src.read(size)
    if len(payload) != size:
        raise RuntimeError("Truncated ISO")
    return payload


def alpine(path, tmp, runner, arch):
    sha, k, rd, version = ALPINE[arch]
    if digest(path) != sha:
        raise ValueError(f"Expected Alpine 3.24.4 virt {arch}")
    with path.open("rb") as src:
        kernel, ramdisk = member(src, *k), member(src, *rd)
    boot = tmp / f"boot-v{version}.img"
    boot.write_bytes(android_boot(kernel, ramdisk, version))
    guest_test(runner, boot, arch, False, tmp)
    if arch == "aarch64":
        pair = tmp / "boot-and-init-v4.iso"
        pair.write_bytes(install_iso({
            "boot.img": android_boot(kernel, b""),
            "init_boot.img": android_boot(b"", ramdisk),
        }))
        guest_test(runner, pair, arch, False, tmp)
    if digest(path) != sha:
        raise RuntimeError("Source Alpine ISO changed")


def android(path, tmp, runner):
    if digest(path) != ANDROID:
        raise ValueError("Expected Android-x86_64 9.0-r2")
    with path.open("rb") as src:
        # Preserve the real Android kernel, initrd, ramdisk and system.sfs unmodified.
        boot = android_boot(member(src, 9236480, 7511040), member(src, 4354048, 1358743), 4)
        ramdisk = member(src, 16748544, 1914143)
        layout = tmp / "android-boot-test.iso"
        size = 942682112
        prefix = install_iso({"boot.img": boot, "ramdisk.img": ramdisk}, tail=("system.sfs", size))
        with layout.open("xb") as dst:
            dst.write(prefix)
            for offset in range(0, size, 1 << 20):
                dst.write(member(src, 18663424 + offset, min(1 << 20, size - offset)))
            dst.write(bytes(-size % 2048))
    rows = subprocess.check_output([runner, layout, "--list"]).splitlines()
    if not any(row.endswith(b"|4|2|android|-1|1|/boot.img") for row in rows):
        raise RuntimeError("Android-x86 boot.img entry missing")
    guest_test(runner, layout, "android9", False, tmp)
    if digest(path) != ANDROID:
        raise RuntimeError("Source Android ISO changed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alpine64", type=Path)
    parser.add_argument("--alpine32", type=Path)
    parser.add_argument("--alpine-arm64", type=Path)
    parser.add_argument("--android9", type=Path)
    args = parser.parse_args()
    if not any(vars(args).values()):
        parser.error("Provide an Alpine and/or Android-x86 image")
    runner = BUILD / ("layer-run" + EXE)
    if not runner.exists():
        parser.error("Run python -B tests/check.py --runner-only first")
    with tempfile.TemporaryDirectory(dir=BUILD) as scratch:
        tmp = Path(scratch)
        for path, arch in ((args.alpine64, "x86_64"), (args.alpine_arm64, "aarch64"), (args.alpine32, "i686")):
            if path:
                alpine(path, tmp, runner, arch)
        if args.android9:
            android(args.android9, tmp, runner)

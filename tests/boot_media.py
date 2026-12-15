"""Offline integration check for self-contained boot.img and Android-x86 paired media.

Only the exact published ISOs and AOSP kernels below are accepted. Images are never downloaded
or altered: the test generates fresh containers in a temporary working directory.
"""
import argparse
import subprocess
import tempfile
from pathlib import Path

from check import BUILD, EXE, build, digest, guest_test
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


# AOSP platform/prebuilts/qemu-kernel @ 3ae16d4c8fd9be345caf1d88281578d10e721892
AOSP = {
    "x86_64": "3f366c20522314f8ccbef89210eabec3491d18997799882e1f0d4d8134e8b937",
    "aarch64": "b950027375a82427604eba65f41de7188737e444b01cb625c61056ffd14cf427",
}


def android_kernel(path, arch, ramdisk, tmp, runner):
    """Use the matching Alpine shell only as an ABI probe, not Android userspace."""
    if digest(path) != AOSP[arch]:
        raise ValueError(f"Expected AOSP Android 15 kernel 6.6.66 for {arch}")
    kernel = path.read_bytes()
    if arch == "aarch64":
        image = tmp / "android15-arm64.iso"
        image.write_bytes(install_iso({
            "boot.img": android_boot(kernel, b""),
            "init_boot.img": android_boot(b"", ramdisk),
        }))
        console = b"ttyAMA0 at MMIO"
    else:
        image = tmp / "android15-x86_64.img"
        image.write_bytes(android_boot(kernel, ramdisk))
        console = b"ttyS0 at I/O 0x3f8"
    result = subprocess.run(
        [runner, image, "--ram", "768", "--cmd", "rdinit=/bin/sh", "--steps", "3500000000",
         "--upon", "~ #", "--keys", "/bin/busybox uname -a\r/bin/busybox echo Layer'AOSP'OK\r",
         "--expect", "LayerAOSPOK"],
        capture_output=True, timeout=300)
    uname = next((line for line in result.stdout.splitlines() if line.startswith(b"Linux (none)")), b"")
    if (result.returncode or b"6.6.66-android15-" not in uname or arch.encode() not in uname or
            console not in result.stdout or b"LayerAOSPOK" not in result.stdout):
        raise RuntimeError(f"{image.name}: {result.stderr[-480:]!r} {result.stdout[-480:]!r}")
    if digest(path) != AOSP[arch]:
        raise RuntimeError("Source Android kernel changed")
    print("AOSP kernel + Alpine test ramdisk: serial input and output OK.", uname.decode())


def member(src, start, size):
    src.seek(start)
    payload = src.read(size)
    if len(payload) != size:
        raise RuntimeError("Truncated ISO")
    return payload


def alpine(path, tmp, runner, arch, aosp=None):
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
    if aosp:
        android_kernel(aosp, arch, ramdisk, tmp, runner)
    if digest(path) != sha:
        raise RuntimeError("Source Alpine ISO changed")


def android(path, tmp, runner, touch=False):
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
    if touch:
        probe = tmp / ("android-touch" + EXE)
        build("tests/android_touch.cpp", probe)
        original = digest(layout)
        subprocess.run([probe, layout], check=True, timeout=220)
        if digest(layout) != original:
            raise RuntimeError("Read-only guest media changed during input test")
    if digest(path) != ANDROID:
        raise RuntimeError("Source Android ISO changed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alpine64", type=Path)
    parser.add_argument("--alpine32", type=Path)
    parser.add_argument("--alpine-arm64", type=Path)
    parser.add_argument("--android9", type=Path)
    parser.add_argument("--touch", action="store_true", help="Also verify the Android guest's getevent stream")
    parser.add_argument("--aosp-x64", type=Path, help="Additional AOSP 6.6 x86_64 kernel probe")
    parser.add_argument("--aosp-arm64", type=Path, help="Additional AOSP 6.6 ARM64 kernel probe")
    args = parser.parse_args()
    if args.touch and not args.android9:
        parser.error("--touch requires --android9")
    if not any(vars(args).values()):
        parser.error("Provide an Alpine and/or Android-x86 image")
    if (args.aosp_x64 and not args.alpine64) or (args.aosp_arm64 and not args.alpine_arm64):
        parser.error("Each AOSP kernel needs an Alpine test ramdisk of the same architecture")
    runner = BUILD / ("layer-run" + EXE)
    if not runner.exists():
        parser.error("Run python -B tests/check.py --runner-only first")
    with tempfile.TemporaryDirectory(dir=BUILD) as scratch:
        tmp = Path(scratch)
        for path, arch, aosp in ((args.alpine64, "x86_64", args.aosp_x64),
                                 (args.alpine_arm64, "aarch64", args.aosp_arm64),
                                 (args.alpine32, "i686", None)):
            if path:
                alpine(path, tmp, runner, arch, aosp)
        if args.android9:
            android(args.android9, tmp, runner, args.touch)

"""Offline checks. Uses only a C++20 compiler, NDK assembly tools and the JDK."""

import argparse
import binascii
import gzip
import hashlib
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from formats import compressed, eltorito, install_iso, linux_disk, pe_header, qcow2

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
JAVA = ROOT / "app/src/main/java/dev/layer/vm"
EXE = ".exe" if os.name == "nt" else ""
HOST = {"Darwin": "darwin", "Windows": "windows", "Linux": "linux"}[platform.system()] + "-x86_64"


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def compiler():
    path = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    if not path:
        raise SystemExit("Set CXX to a Clang or GCC compiler with C++20 and __int128.")
    return path


def build(main, output, sanitize=False):
    sources = sorted((ROOT / "engine").glob("*.cpp"))
    flags = ["-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror"]
    if sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    elif os.name == "nt":
        flags += ["-static"]
    run(compiler(), *flags, "-I", ROOT / "engine", *sources, ROOT / main, "-o", output)


def direct_kernel(temp, tool, bits):
    obj = temp / "guest.o"
    payload = temp / "payload"
    arch = "x86_64" if bits == 64 else "i386"
    addr = "0x100200" if bits == 64 else "0x100000"
    src = ROOT / "tests" / f"guest{bits}.S"
    run(tool / ("clang" + EXE), f"--target={arch}-none-elf", "-c", src, "-o", obj)
    run(
        tool / ("ld.lld" + EXE),
        "-m",
        "elf_" + arch,
        "-Ttext=" + addr,
        "--oformat=binary",
        obj,
        "-o",
        payload,
    )
    data = bytearray(8192)
    data[0x1F1] = 1
    data[510:512] = b"\x55\xaa"
    data[0x201] = 0x7F
    data[0x202:0x206] = b"HdrS"
    data[0x206] = 12
    data[0x207] = 2
    data[0x211] = 1
    data[0x236] = int(bits == 64)
    begin = 1024 + (512 if bits == 64 else 0)
    binary = payload.read_bytes()
    data[begin : begin + len(binary)] = binary
    (temp / f"direct{bits}.bin").write_bytes(data)


def fixtures(tmp):
    ndk = Path(os.environ["ANDROID_NDK"]).resolve()
    tool = ndk / "toolchains/llvm/prebuilt" / HOST / "bin"
    run(sys.executable, "-B", ROOT / "tools/build.py", "--guest-only")
    lab = (BUILD / "lab.img").read_bytes()
    (tmp / "lab64.img").write_bytes((BUILD / "lab64.img").read_bytes())
    run(
        tool / ("clang" + EXE),
        "--target=aarch64-none-elf",
        "-c",
        ROOT / "tests/guestArm.S",
        "-o",
        tmp / "arm.o",
    )
    run(
        tool / ("ld.lld" + EXE),
        "-m",
        "aarch64elf",
        "-Ttext=0",
        "--oformat=binary",
        tmp / "arm.o",
        "-o",
        tmp / "armcheck.img",
    )
    arm = (BUILD / "labarm.img").read_bytes()
    (tmp / "labarm.img").write_bytes(arm)
    (tmp / "arm-disk.qcow2").write_bytes(qcow2(linux_disk(arm)))
    compressed_arm = gzip.compress(arm, mtime=0)
    (tmp / "Image.gz").write_bytes(compressed_arm)
    (tmp / "arm-gzip.iso").write_bytes(install_iso({"boot": {"Image.gz": compressed_arm}}))
    # A stored DEFLATE block, extra data, original filename, comment and FHCRC.
    stored = gzip.compress(arm, compresslevel=0, mtime=0)
    header = stored[:3] + b"\x1e" + stored[4:10] + b"\x02\x00ABImage\x00test\x00"
    header += struct.pack("<H", binascii.crc32(header) & 0xFFFF)
    (tmp / "arm-gzip.qcow2").write_bytes(qcow2(linux_disk(header + stored[10:])))
    (tmp / "data.gz").write_bytes(gzip.compress(bytes(4096), compresslevel=0, mtime=0))
    wrapper = bytearray(4096)
    struct.pack_into("<2s2x4sII8x4s", wrapper, 0, b"MZ", b"zimg", 4096, len(compressed_arm), b"gzip")
    struct.pack_into("<I4sH", wrapper, 60, 64, b"PE\0\0", 0xAA64)
    (tmp / "arm-zboot.iso").write_bytes(install_iso({"boot": {"vmlinuz_virt": wrapper + compressed_arm}}))
    for name, offset, value in (
        ("bad-size", 16, 2**64 - 1),
        ("bad-start", 8, 2**64 - 4),
        ("16k", 24, 4),
        ("be", 24, 3),
    ):
        data = bytearray(arm)
        struct.pack_into("<Q", data, offset, value)
        (tmp / f"arm-{name}.img").write_bytes(data)
    cd = eltorito(lab)
    v3 = qcow2(lab)
    for name, data in {
        "lab.img": lab,
        "v2.qcow2": qcow2(lab, 2),
        "v3.qcow2": v3,
        "cd.iso": cd,
        "cd.qcow2": qcow2(cd),
        "broken.delta": b"LYRD",
        "fixed.qcow2": compressed(lab, True),
        "compressed.qcow2": compressed(lab),
    }.items():
        (tmp / name).write_bytes(data)
    for bits in (32, 64):
        direct_kernel(tmp, tool, bits)
    kernel = (tmp / "direct64.bin").read_bytes()
    small = (tmp / "direct32.bin").read_bytes()
    files = {"VMLINUZ_32": small, "VMLINUZ_64": kernel, "INITRAMFS_64": b"rd64", "INITRAMFS_32": b"rd32"}
    (tmp / "dual.iso").write_bytes(install_iso(files))
    branches = {
        "boot": {
            "x86_64": {"linux": kernel, "initrd.img": b"rd64"},
            "i386": {"linux": small, "initrd.gz": b"rd32"},
        }
    }
    (tmp / "nested.iso").write_bytes(install_iso(branches))
    arm_branch = {"arm64": {"image": arm, "initrd.img": b"rdarm"}}
    (tmp / "triple.iso").write_bytes(install_iso({"boot": {**branches["boot"], **arm_branch}}))
    (tmp / "mixed.iso").write_bytes(
        install_iso({"boot": {"i386": branches["boot"]["i386"], **arm_branch}})
    )
    (tmp / "dual.qcow2").write_bytes(qcow2(install_iso(files)))
    uefi = {"efi": {"boot": {"bootx64.efi": pe_header(0x8664)}}}
    win = {"bootmgr": b"test", "sources": {"boot.wim": b"MSWIM\0\0\0"}}
    (tmp / "win.iso").write_bytes(install_iso({**uefi, **win}))
    (tmp / "hybrid.iso").write_bytes(install_iso({**uefi, **branches}))
    (tmp / "uefi.iso").write_bytes(install_iso(uefi))
    (tmp / "arm.iso").write_bytes(install_iso({"efi": {"boot": {"bootaa64.efi": pe_header(0xAA64)}}}))
    (tmp / "badpe.iso").write_bytes(
        install_iso({"efi": {"boot": {"bootaa64.efi": pe_header(0xAA64, 0xFFFFFFFF)}}})
    )
    (tmp / "nowim.iso").write_bytes(
        install_iso({"bootmgr": b"test", "sources": {"boot.wim": b"invalid!"}})
    )
    (tmp / "arm.img").write_bytes(bytes(56) + b"ARM\x64" + bytes(452))
    (tmp / "pe.img").write_bytes(pe_header(0x8664))
    (tmp / "disk.qcow2").write_bytes(qcow2(linux_disk(kernel)))
    (tmp / "mbr.img").write_bytes(linux_disk(kernel, "mbr", False))
    (tmp / "ext.img").write_bytes(linux_disk(kernel, None))
    invalid = {
        "empty": b"",
        "short": lab[:511],
        "misaligned": lab[:513],
        "no-mbr": bytes(512),
        "android": b"ANDROID!" + lab[8:],
        "android-sparse": b"\x3a\xff\x26\xed" + lab[4:],
        "archive": b"PK\x03\x04" + lab[4:],
        "truncated": v3[:513],
    }
    for tag, offset, fmt, value in (
        ("old", 4, ">I", 1),
        ("backing", 8, ">Q", 120),
        ("crypt", 32, ">I", 1),
        ("overflow", 24, ">Q", 2**64 - 1),
        ("cluster", 20, ">I", 63),
        ("invalid-l1", 40, ">Q", 0xFFFF_FFFF_FFFE_0000),
        ("flags", 72, ">Q", 4),
        ("invalid-l2", 3 * 65536, ">Q", 123),
        ("compressed-null", 4 * 65536, ">Q", 1 << 62),
        ("broken-deflate", 4 * 65536, ">Q", (1 << 62) | 5 * 65536),
        ("size", 100, ">I", 8),
        ("data-past-eof", 4 * 65536, ">Q", 0xFFFF_0000),
    ):
        blob = bytearray(v3)
        struct.pack_into(fmt, blob, offset, value)
        invalid[tag] = blob
    for tag, offset, fmt, value in (
        ("bad-checksum", 0, "<B", 2),
        ("bad-lba", 40, "<I", 0xFFFF_FFFF),
        ("bad-load-address", 34, "<H", 0xFFFF),
        ("bad-platform", 33, "<B", 5),
    ):
        blob = bytearray(cd)
        struct.pack_into(fmt, blob, 22 * 2048 + offset, value)
        invalid[tag] = blob
    for tag, offset, value in (
        ("bad-extent", 52 + 8, 0xFFFF),
        ("bad-inode-size", 4, 0xFFFFFFF),
        ("bad-degree", 46, 0xFFFFFFFF),
        ("missing-kernel", 52, 1),
    ):
        blob = linux_disk(kernel, None)
        struct.pack_into("<I", blob, 5 * 1024 + 11 * 128 + offset, value)
        invalid[tag] = blob
    for tag, blob in invalid.items():
        (tmp / tag).write_bytes(blob)
    return list(invalid)


def java_test(tmp):
    java = Path(os.environ["JAVA_HOME"]).resolve() / "bin"
    run(
        java / ("javac" + EXE),
        "-encoding",
        "UTF-8",
        "-d",
        tmp,
        JAVA / "Terminal.java",
        JAVA / "Touch.java",
        JAVA / "Pacer.java",
        ROOT / "tests/ConsoleTest.java",
    )
    run(java / ("java" + EXE), "-cp", tmp, "dev.layer.vm.ConsoleTest")


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as src:
        for chunk in iter(lambda: src.read(1024**2), b""):
            value.update(chunk)
    return value.hexdigest()


def guest_test(runner, path, arch, full, tmp):
    base = digest(path)
    ram = {
        "aarch64": 384,
        "debian": 1024,
        "debian-arm64": 1024,
        "android9": 768,
        "x86_64": 384,
        "cirros": 384,
        "cirros-arm64": 384,
    }.get(arch, 256)
    cmd = [runner, path, "--ram", ram]
    cirros = arch in ("cirros", "cirros-arm64")
    if cirros:
        # Cold boot generates host keys and waits for metadata without a NIC.
        # The work before the login prompt varies significantly between boots.
        cmd += ["--steps", 36000000000, "--delta", tmp / f"{arch}.delta", "--expect", "cirros login:"]
        expected = [b"cirros login:", b"initramfs loading root"]
        if arch == "cirros-arm64":
            expected.append(b"console=ttyAMA0")
    elif arch in ("debian", "debian-arm64"):
        cmd += ["--steps", 11000000000, "--expect", "English [*]"]
        expected = [b"DEBIAN_FRONTEND=text", b"Select a language", b"Language:", b"English"]
    elif arch == "android9":
        cmd += [
            "--display",
            "960x600",
            "--steps",
            3500000000,
            "--upon",
            "continue booting",
            "--keys",
            (
                "uname -m\rgrep ro.build.version.release /system/build.prop\r"
                "cat /proc/fb\rcat /sys/class/graphics/fb0/virtual_size\r"
            ),
            "--expect",
            "960,600",
        ]
        expected = [
            b"found at /dev/vda",
            b"x86_64",
            b"ro.build.version.release=9",
            b"0 VESA VGA",
            b"960,600",
        ]
    elif arch == "dos":
        cmd += ["--delta", tmp / "dos.delta", "--keys", "1\rn\rver\r", "--steps", 35000000]
        expected = [b"FreeDOS", b"FreeCom"]
    elif full:
        cmd += [
            "--steps",
            11000000000,
            "--upon",
            "login:",
            "--keys",
            "root\r",
            "--upon",
            "localhost:~#",
            "--keys",
            "uname -m\recho Layer'Live'OK\r",
            "--expect",
            "LayerLiveOK",
        ]
        expected = [b"Welcome to Alpine Linux", arch.encode(), b"localhost:~#", b"LayerLiveOK"]
        if arch == "aarch64":
            expected += [b"rtc-pl031", b"setting system clock to"]
    else:
        line = "/bin/busybox uname -m\r/bin/busybox echo Layer'Boot'OK\r"
        cmd += [
            "--cmd",
            "rdinit=/bin/sh",
            "--steps",
            2600000000,
            "--upon",
            "~ #",
            "--keys",
            line,
            "--expect",
            "LayerBootOK",
        ]
        expected = [b"Run /bin/sh", arch.encode(), b"LayerBootOK"]
    print(f"Running {path.name} ({arch})", flush=True)
    result = run(*cmd, stdout=subprocess.PIPE, timeout=1200)
    if cirros:
        if b"copying initramfs" not in result.stdout or any(
            part not in result.stdout for part in expected
        ):
            raise RuntimeError("CirrOS did not populate the fresh disk")
        result = run(*cmd, stdout=subprocess.PIPE, timeout=1200)
        if b"copying initramfs" in result.stdout:
            raise RuntimeError("CirrOS failed to preserve the root filesystem")
    if any(part not in result.stdout for part in expected) or b"Kernel panic" in result.stdout:
        raise RuntimeError("Boot check failed: " + repr(result.stdout[-512:]))
    if base != digest(path):
        raise RuntimeError("The source media changed during the test")
    print(f"{arch} boot OK. SHA-256 {base}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--runner-only", action="store_true")
    parser.add_argument("--alpine32", type=Path)
    parser.add_argument("--alpine64", type=Path)
    parser.add_argument("--alpine-arm64", type=Path)
    parser.add_argument("--freedos", type=Path)
    parser.add_argument(
        "--android9", type=Path, help="Android-x86 9.0-r2 x86_64 ISO debug terminal and LFB"
    )
    parser.add_argument("--cirros", type=Path, help="Boot and reboot a CirrOS x86-64 0.6.3 QCOW2")
    parser.add_argument("--cirros-arm64", type=Path, help="Boot and reboot a CirrOS arm64 0.6.3 QCOW2")
    parser.add_argument(
        "--debian", type=Path, help="Start the Debian 13 amd64 text installer from mini.iso"
    )
    parser.add_argument(
        "--debian-arm64", type=Path, help="Start the Debian 13 arm64 text installer from mini.iso"
    )
    parser.add_argument(
        "--full", action="store_true", help="Boot an Alpine virt Live ISO through local login"
    )
    args = parser.parse_args()
    BUILD.mkdir(exist_ok=True)
    runner = BUILD / ("layer-run" + EXE)
    if any(
        (
            args.runner_only,
            args.alpine32,
            args.alpine64,
            args.alpine_arm64,
            args.freedos,
            args.cirros,
            args.cirros_arm64,
            args.debian,
            args.debian_arm64,
            args.android9,
        )
    ):
        build("tools/runner.cpp", runner, args.sanitize)
        if args.runner_only:
            print(runner)
            return
    with tempfile.TemporaryDirectory(dir=BUILD) as work:
        tmp = Path(work)
        invalid = fixtures(tmp)
        test = tmp / ("test" + EXE)
        build("tests/engine.cpp", test, args.sanitize)
        run(test, *invalid, cwd=tmp, timeout=120)
        java_test(tmp)
        for path, arch in (
            (args.freedos, "dos"),
            (args.android9, "android9"),
            (args.alpine32, "i686"),
            (args.alpine64, "x86_64"),
            (args.alpine_arm64, "aarch64"),
            (args.cirros, "cirros"),
            (args.cirros_arm64, "cirros-arm64"),
            (args.debian, "debian"),
            (args.debian_arm64, "debian-arm64"),
        ):
            if path:
                guest_test(runner, path.resolve(), arch, args.full, tmp)


if __name__ == "__main__":
    main()

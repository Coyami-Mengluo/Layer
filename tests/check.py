"""Offline checks. Uses only a C++20 compiler, NDK assembly tools and the JDK."""

import argparse
import binascii
import gzip
import hashlib
import io
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile
from pathlib import Path

from formats import android_boot, compressed, eltorito, install_iso, linux_disk, pe_header, qcow2, uki

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"guest"))
BUILD = ROOT / "build"
JAVA = ROOT / "app/src/main/java/dev/layer/vm"
EXE = ".exe" if os.name == "nt" else ""
HOST = {"Darwin": "darwin", "Windows": "windows", "Linux": "linux"}[
    platform.system()
] + "-x86_64"


def run(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, **kwargs)


def compiler():
    path = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    if not path:
        raise SystemExit("Set CXX to a Clang or GCC compiler with C++20 and __int128.")
    return path


def build(main, output, sanitize=False, whp=False):
    sources = sorted((ROOT / "engine").glob("*.cpp"))
    flags = ["-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror"]
    libraries=[]
    if main == "tests/engine.cpp":
        flags += ["-DLAYER_ANDROID_COMPOSER", "-I", BUILD]
    if whp:
        sources.append(ROOT / "tools/whp.cpp")
        flags.append("-DLAYER_WHP")
        libraries.append("-lwinhvplatform")
    if sys.platform.startswith("linux"):
        libraries.append("-ldl")
    if os.name != "nt":
        flags += ["-pthread"]
    if sanitize:
        flags += [
            "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer",
        ]
    elif os.name == "nt":
        flags += ["-static"]
    run(compiler(), *flags, "-I", ROOT / "engine", *sources, ROOT / main, *libraries, "-o", output)


def direct_kernel(temp, tool, bits, fixture=None):
    obj = temp / "guest.o"
    payload = temp / "payload"
    arch = "x86_64" if bits == 64 else "i386"
    addr = "0x100200" if bits == 64 else "0x100000"
    label = fixture or bits
    src = ROOT / "tests" / f"guest{label}.S"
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
    binary = payload.read_bytes()
    if fixture == "3D":
        from tiles import scene

        binary += scene()
    write_direct(temp, label, bits, binary)


def write_direct(temp, label, bits, binary):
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
    data[begin : begin + len(binary)] = binary
    (temp / f"direct{label}.bin").write_bytes(data)


def boot_fixtures(tmp, cd, kernel):
    casper = {
        "vmlinuz": kernel,
        "initrd": b"test",
        "filesystem.squashfs": b"hsqs" + bytes(92),
        "filesystem.manifest": b"ubuntu-desktop\t1.0\ngnome-shell\t42.9\n",
    }
    (tmp / "desktop.iso").write_bytes(install_iso({"casper": casper}))
    casper["filesystem.manifest"] = b"gnome-shell-doc\t42.9\n"
    (tmp / "other-live.iso").write_bytes(install_iso({"casper": casper}))
    casper["filesystem.squashfs"] = b"none" + bytes(92)
    (tmp / "fake-live.iso").write_bytes(install_iso({"casper": casper}))
    label = b"# test\nLABEL=ROOT  / ext4 defaults 0 1\nLABEL=BOOT\t/boot ext4 defaults 0 2\n"
    uuid = label.replace(
        b"LABEL=ROOT", b"UUID=aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa"
    ).replace(b"LABEL=BOOT", b"UUID=bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb")
    (tmp / "split.img").write_bytes(linux_disk(kernel, mounts=label))
    (tmp / "split-uuid.img").write_bytes(linux_disk(kernel, mounts=uuid))
    (tmp / "split-invalid.img").write_bytes(linux_disk(kernel, mounts=label + label))

    # A real boot catalog plus two kernels of one architecture. The earlier
    # kernel has no matching initrd. Don't borrow a different kernel's initrd.
    iso = install_iso(
        {"boot": {"vmlinuz-old": kernel, "vmlinuz-new": kernel, "initrd-new": b"new"}}
    )
    sector = len(iso) // 2048
    iso[17 * 2048 : 18 * 2048] = cd[17 * 2048 : 18 * 2048]
    iso[18 * 2048 : 19 * 2048] = cd[18 * 2048 : 19 * 2048]
    struct.pack_into("<I", iso, 17 * 2048 + 71, sector)
    iso += cd[22 * 2048 :]
    struct.pack_into("<I", iso, sector * 2048 + 40, sector + 2)
    (tmp / "choices.iso").write_bytes(iso)
    iso[sector * 2048 + 28] ^= 1
    (tmp / "bad-catalog.iso").write_bytes(iso)

    # Synthetic Windows-style UDF boot records, not system binaries.
    udf = bytearray(cd[: 26 * 2048])
    for index, magic in enumerate((b"BEA01", b"NSR02", b"TEA01"), 19):
        off = 2048 * index
        udf[off : off + 2048] = (b"\0" + magic + b"\1").ljust(2048, b"\0")
    udf[22 * 2048 + 33] = 0
    udf[24 * 2048 :] = b"CDBOOT: BOOTMGR BOOTFIX.BIN".ljust(4096, b"\0")
    (tmp / "udf.iso").write_bytes(udf)
    udf[24 * 2048] = 0
    (tmp / "other-udf.iso").write_bytes(udf)
    for oem in ("Xiaomi", "Generic"):
        dest = tmp / (oem + ".bin")
        with zipfile.ZipFile(dest, "w") as z:
            z.writestr(
                "META-INF/com/android/metadata", f"ota-type=AB\npost-build={oem}/test\n"
            )
            z.writestr("payload.bin", b"CrAU" + bytes(512))
        data = bytearray(dest.read_bytes())
        data[14] ^= 1
        (tmp / "bad-crc.zip").write_bytes(data)
    (tmp / "partition.img").write_bytes(b"ANDROID!" + bytes(504))
    (tmp / "ota.img").write_bytes(b"CrAU" + struct.pack(">Q", 2) + bytes(500))


def harmony_fixture(tmp):
    prefix="openharmony-qemu-x86_64-x86_64_virt-phone"
    def bundle(extra=False):
        data=io.BytesIO()
        with tarfile.open(fileobj=data,mode="w",format=tarfile.USTAR_FORMAT) as archive:
            def put(name,payload):
                header=tarfile.TarInfo(prefix+"/images/"+name)
                header.size=len(payload)
                archive.addfile(header,io.BytesIO(payload))
            for name in ("updater","system","vendor","sys_prod","chip_prod","userdata"):
                part=bytearray(4096)
                if name=="userdata":
                    struct.pack_into("<I",part,1024,0xf2f52010)
                else:
                    struct.pack_into("<H",part,1080,0xef53)
                put(name+".img",part)
            put("bzImage",(tmp/"directWide.bin").read_bytes())
            put("ramdisk.img",gzip.compress(bytes(range(256))*4,compresslevel=0,mtime=0))
            if extra:
                put("system.img",bytes(4096))
        return data.getvalue()
    good=bundle()
    (tmp/"oh.tar").write_bytes(good)
    (tmp/"oh.tar.gz").write_bytes(gzip.compress(good,mtime=0))
    damaged=bytearray(good)
    damaged[512+4096+104]^=1
    wrong=bytearray(good)
    wrong[512+4096+512+1080]^=1
    alias=good.replace(b"/images/system.img",b"/images/../bad.img")
    return {"oh-truncated":good[:8192],"oh-checksum":damaged,"oh-fs":wrong,
            "oh-duplicate":bundle(True),"oh-wrong-member":alias}

def fixtures(tmp):
    ndk = Path(os.environ["ANDROID_NDK"]).resolve()
    tool = ndk / "toolchains/llvm/prebuilt" / HOST / "bin"
    run(sys.executable, "-B", ROOT / "tools/build.py", "--guest-only")
    entry = bytes(map(int, (BUILD / "layer_composer.inc").read_text().rstrip(",\r\n").split(",")))
    assert 1024 < len(entry) <= 64 * 1024 and not len(entry) % 512 and not any(entry[-1024:])
    with tarfile.open(fileobj=io.BytesIO(entry)) as tar:
        assert tar.getnames() == ["hwcomposer.ranchu.so", "gralloc.ranchu.so"]
        for member in tar.getmembers():
            module = tar.extractfile(member).read()
            assert module == (BUILD / member.name).read_bytes()
            assert module[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<HH", module, 16) == (3, 183)
            assert b"\0HMI\0" in module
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
    (tmp / "arm-gzip.iso").write_bytes(
        install_iso({"boot": {"Image.gz": compressed_arm}})
    )
    # A stored DEFLATE block, extra data, original filename, comment and FHCRC.
    stored = gzip.compress(arm, compresslevel=0, mtime=0)
    header = stored[:3] + b"\x1e" + stored[4:10] + b"\x02\x00ABImage\x00test\x00"
    header += struct.pack("<H", binascii.crc32(header) & 0xFFFF)
    (tmp / "arm-gzip.qcow2").write_bytes(qcow2(linux_disk(header + stored[10:])))
    (tmp / "data.gz").write_bytes(gzip.compress(bytes(4096), compresslevel=0, mtime=0))
    wrapper = bytearray(4096)
    struct.pack_into(
        "<2s2x4sII8x4s", wrapper, 0, b"MZ", b"zimg", 4096, len(compressed_arm), b"gzip"
    )
    struct.pack_into("<I4sH", wrapper, 60, 64, b"PE\0\0", 0xAA64)
    (tmp / "arm-zboot.iso").write_bytes(
        install_iso({"boot": {"vmlinuz_virt": wrapper + compressed_arm}})
    )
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
    direct_kernel(tmp,tool,64,"Smp")
    direct_kernel(tmp,tool,64,"Locks")
    direct_kernel(tmp,tool,64,"Wide")
    direct_kernel(tmp,tool,64,"Screen")
    direct_kernel(tmp,tool,64,"3D")
    kernel = (tmp / "direct64.bin").read_bytes()
    boot_fixtures(tmp, cd, kernel)
    for version, page, payload in [(0, 2048, kernel), (1, 8192, kernel), (3, 4096, arm), (4, 4096, kernel)]:
        (tmp / f"boot-v{version}.img").write_bytes(android_boot(payload, b"rd123", version, page))
    (tmp / "boot-kernel-gz.img").write_bytes(android_boot(compressed_arm, b"rd123"))
    for name, pos, version in (
        ("gki", 0x300, b"6.6.66-android15-8-test ignore_this=1"),
        ("not-gki", 0x300, b"6.6.66-test (build-android15)"),
        ("bad-version", 0x480, b"6.6.66-android15-8-test"),
    ):
        sample = bytearray(kernel)
        struct.pack_into("<H", sample, 0x20E, pos - 0x200)
        sample[pos:pos + len(version)] = version
        (tmp / (name + ".img")).write_bytes(android_boot(sample, b"rd123"))
    (tmp / "boot-prefix.img").write_bytes(android_boot(kernel * 4, b"rd123")[:16384])
    pair = {"boot.img": android_boot(kernel, b"rd123"), "ramdisk.img": b"init", "system.sfs": b"hsqs" + bytes(92)}
    (tmp / "android-boot.iso").write_bytes(install_iso(pair))
    (tmp / "android-normal.iso").write_bytes(install_iso({**pair, "kernel": kernel, "initrd.img": b"old"}))
    (tmp / "android-missing.iso").write_bytes(install_iso({"boot.img": pair["boot.img"]}))
    (tmp / "android-mismatch.iso").write_bytes(install_iso({**pair, "boot.img": android_boot(arm, b"rd123")}))
    split = {"boot.img": android_boot(arm, b""), "init_boot.img": android_boot(b"", b"rd123")}
    for name, files in {
        "split-boot": split,
        "split-mixed": {**split, "boot.img": android_boot(arm, b"duplicate")},
        "split-wrong": {**split, "init_boot.img": android_boot(b"", b"rd123", 3)},
        "split-vendor": {**split, "vendor_boot.img": b"VNDRBOOT" + bytes(4088)},
        "split-empty": {**split, "init_boot.img": android_boot(b"", b"")},
        "split-cut": {**split, "init_boot.img": split["init_boot.img"][:-1]},
        "split-signed": {**split, "init_boot.img": split["init_boot.img"] + b"AVBf"},
        "split-android": {**pair, **split, "boot.img": android_boot(kernel, b"")},
        "split-android-x86": {**pair, **split},
    }.items():
        (tmp / (name + ".iso")).write_bytes(install_iso(files))
    small = (tmp / "direct32.bin").read_bytes()
    files = {
        "VMLINUZ_32": small,
        "VMLINUZ_64": kernel,
        "INITRAMFS_64": b"rd64",
        "INITRAMFS_32": b"rd32",
    }
    (tmp / "dual.iso").write_bytes(install_iso(files))
    branches = {
        "boot": {
            "x86_64": {"linux": kernel, "initrd.img": b"rd64"},
            "i386": {"linux": small, "initrd.gz": b"rd32"},
        }
    }
    (tmp / "nested.iso").write_bytes(install_iso(branches))
    arm_branch = {"arm64": {"image": arm, "initrd.img": b"rdarm"}}
    (tmp / "triple.iso").write_bytes(
        install_iso({"boot": {**branches["boot"], **arm_branch}})
    )
    (tmp / "mixed.iso").write_bytes(
        install_iso({"boot": {"i386": branches["boot"]["i386"], **arm_branch}})
    )
    (tmp / "dual.qcow2").write_bytes(qcow2(install_iso(files)))
    uefi = {"efi": {"boot": {"bootx64.efi": pe_header(0x8664)}}}
    win = {"bootmgr": b"test", "sources": {"boot.wim": b"MSWIM\0\0\0"}}
    (tmp / "win.iso").write_bytes(install_iso({**uefi, **win}))
    (tmp / "hybrid.iso").write_bytes(install_iso({**uefi, **branches}))
    (tmp / "uefi.iso").write_bytes(install_iso(uefi))
    (tmp / "arm.iso").write_bytes(
        install_iso({"efi": {"boot": {"bootaa64.efi": pe_header(0xAA64)}}})
    )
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
    for name, release in (
        ("desktop", b"DISTRIB_ID=Ubuntu\nDISTRIB_RELEASE=22.04\n"),
        ("other", b"DISTRIB_ID=UbuntuDerivative\n"),
        ("oversized", b"DISTRIB_ID=Ubuntu\n" + bytes(4096)),
    ):
        (tmp / (name + ".qcow2")).write_bytes(qcow2(linux_disk(kernel, None, desktop_release=release)))
    invalid = {
        **harmony_fixture(tmp),
        "empty": b"",
        "short": lab[:511],
        "misaligned": lab[:513],
        "no-mbr": bytes(512),
        "android": b"ANDROID!" + lab[8:],
        "android-sparse": b"\x3a\xff\x26\xed" + lab[4:],
        "archive": b"PK\x03\x04" + lab[4:],
        "truncated": v3[:513],
    }
    (tmp / "linux.efi").write_bytes(uki(kernel, b"rd123"))
    (tmp / "linux-arm.efi").write_bytes(uki(compressed_arm, b"rd123", 0xAA64))
    (tmp / "linux-no-rd.efi").write_bytes(uki(kernel, b""))
    invalid["uki-machine"] = uki(arm, b"rd123")
    invalid["uki-cut"] = uki(kernel, b"rd123")[:-1]
    invalid["uki-bad-linux"] = uki(bytes(8192), b"rd123")
    opt = 128 + 24
    sec = opt + 240
    for tag, at, fmt, value in (
        ("not-efi", opt + 68, "H", 3),
        ("opt", opt, "H", 0x10B),
        ("headers", opt + 60, "I", 64),
        ("count", 128 + 6, "H", 0xffff),
        ("cert", opt + 112 + 4 * 8, "I", 0x1000),
        ("short", opt + 108, "I", 2),
        ("offset", sec + 40 + 20, "I", 0xfffffffe),
        ("too-large", sec + 40 + 8, "I", 0xffffffff),
        ("dupe", sec + 80, "8s", b".linux"),
        ("alias", sec + 80 + 20, "I", 1536),
        ("extra", sec + 80, "8s", b".profile"),
        ("board", sec + 80, "8s", b".dtb"),
    ):
        sample = uki(kernel, b"rd123")
        struct.pack_into("<" + fmt, sample, at, value)
        invalid["uki-" + tag] = sample
    for tag, version, at, value in (
        ("boot-page", 0, 36, 6000),
        ("boot-stage", 0, 24, 13),
        ("boot-dtbo", 1, 1632, 10),
        ("boot-offset", 1, 1636, 4096),
        ("boot-legacy-size", 1, 1644, 0),
        ("boot-dtb", 1, 40, 2),
        ("boot-reserved", 3, 24, 11),
        ("boot-missing", 4, 8, 0),
        ("boot-no-ramdisk", 4, 12, 0),
        ("boot-oversize", 4, 8, 0xFFFFFFFF),
        ("boot-oversize-rd", 4, 12, 0xFFFFFFFF),
        ("boot-size", 4, 20, 1580),
        ("boot-version", 4, 40, 5),
        ("boot-signature", 4, 1580, 4096),
    ):
        blob = android_boot(kernel, b"rd123", version)
        struct.pack_into("<I", blob, at, value)
        invalid[tag] = blob
    valid = android_boot(kernel, b"rd123")
    invalid["boot-cut"] = valid[:-1]
    invalid["boot-tail"] = valid + b"extra"
    invalid["boot-not-linux"] = android_boot(bytes(8192), b"rd123")
    invalid["boot-vendor"] = b"VNDRBOOT" + bytes(4088)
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
        JAVA / "GuestInput.java",
        JAVA / "Pacer.java",
        JAVA / "BootOptions.java",
        JAVA / "CpuPlan.java",
        JAVA / "OpenHarmonyMedia.java",
        JAVA / "VerifiedMedia.java",
        JAVA / "PasteText.java",
        ROOT / "tests/HarmonyImport.java",
        ROOT / "tests/ConsoleTest.java",
    )
    run(java / ("java" + EXE), "-cp", tmp, "dev.layer.vm.ConsoleTest",tmp)


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as src:
        for chunk in iter(lambda: src.read(1024**2), b""):
            value.update(chunk)
    return value.hexdigest()


def capture_test(runner, tmp):
    # The ARM fixture writes an unaligned 64-bit value across a framebuffer
    # page. Check that BGRX rows are exported as exact packed RGB triples.
    dest = tmp / "capture.ppm"
    cmd = [
        runner,
        tmp / "armcheck.img",
        "--ram",
        64,
        "--display",
        "640x480",
        "--steps",
        1000,
        "--capture",
        dest,
    ]
    run(*cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
    frame = dest.read_bytes()
    header = b"P6\n640 480\n255\n"
    offset = len(header) + 1023 * 3
    if (
        not frame.startswith(header)
        or len(frame) != len(header) + 640 * 480 * 3
        or frame[offset : offset + 9] != bytes.fromhex("778800334455000011")
    ):
        raise RuntimeError("Framebuffer capture mismatch")
    guard = b"keep this file"
    dest.write_bytes(guard)
    result = subprocess.run([str(a) for a in cmd], capture_output=True, timeout=30, check=False)
    if result.returncode != 2 or dest.read_bytes() != guard:
        raise RuntimeError("Capture did not protect existing file")
    print("RGB capture and file protection OK")


def graphics_test(runner,tmp,whp):
    """Verify the full guest PCI path, not just a host-side GL draw."""
    from tiles import scene
    frames=[]
    image=tmp / "direct3D.bin"
    for index,steps in enumerate((250000, 194000000)):
        target=tmp / f"tiles{index}.ppm"
        cmd=[runner,image,"--ram",64,"--gpu3d","--display","640x480","--capture",target]
        probe=run(*cmd,"--steps",steps,capture_output=True,timeout=120)
        metrics=probe.stderr.decode(errors="replace")
        draws=re.search(r"draws=(\d+)",metrics)
        if (b"3D" not in probe.stdout or b"!" in probe.stdout or not draws or
            int(draws[1])<1+index*30 or metrics.count("errors=0")!=2):
            raise RuntimeError(f"3D queue failed: {metrics}")
        data=target.read_bytes()
        header=b"P6\n640 480\n255\n"
        pixels=data[len(header):]
        if not data.startswith(header) or len(pixels)!=640*480*3:
            raise RuntimeError("Unexpected 3D framebuffer")
        blue=teal=pale=0
        for p in range(0,len(pixels),39):
            r,g,b=pixels[p:p+3]
            if b>130 and b>g*1.4:blue+=1
            if g>85 and g>2*r and b<g*1.3:teal+=1
            if r>100 and b>200 and b>r:pale+=1
        if min(blue,teal,pale)<150:
            raise RuntimeError(f"Missing geometry {blue}, {teal}, {pale}")
        frames.append(pixels)
        buffered=re.search(r"buffered=(\d+) uploaded=(\d+)",metrics)
        if not buffered or buffered[1]!=draws[1]:
            raise RuntimeError("3D guest failed to use GPU buffers")
        if not index:
            first_upload=int(buffered[2])
        elif int(buffered[2])!=first_upload:
            raise RuntimeError("Static vertex/index buffers uploaded again")
        print(next(line for line in metrics.splitlines() if line.startswith("Layer 3D ")))
    if sum(a!=b for a,b in zip(*frames))<35000:
        raise RuntimeError("3D uniform update did not move the scene")
    payload=image.read_bytes()
    data=scene()
    if not payload.endswith(data):
        raise RuntimeError("Unexpected graphics fixture")
    head=payload[:-len(data)]
    for name in ("partial","packed","depth","bad-index","copy-index","feedback"):
        guest=tmp/f"{name}.bin"
        output=tmp/f"{name}.ppm"
        guest.write_bytes(head+scene(variant=name))
        p=run(runner,guest,"--ram",64,"--gpu3d","--display","640x480","--steps",250000,
              "--capture",output,capture_output=True,timeout=30)
        info=p.stderr.decode(errors="replace")
        if name in ("bad-index","copy-index","feedback"):
            expected="invalid feedback" if name=="feedback" else "vertex range"
            if b"!" not in p.stdout or expected not in info:
                raise RuntimeError(f"Unexpected handling of {name}: {info}")
            continue
        if info.count("errors=0")!=2 or "draws=2 " not in info:
            raise RuntimeError(f"Invalid {name} draw: {info}")
        frame=output.read_bytes()[len(header):]
        if name!="depth" and frame!=frames[0]:
            raise RuntimeError(f"GPU and packed paths disagree on {name}")
        if name=="partial" and f"uploaded={first_upload+12} " not in info:
            raise RuntimeError(f"Unexpected upload extent: {info}")
        if name=="depth" and (frame==frames[0] or len(set(frame[::37]))<30):
            raise RuntimeError("Depth texture was not sampled")
    print("GPU buffer reuse, partial edits, fallback, bounds and depth OK")
    # The bundled demo sleeps until IRQ0. It must keep animating without
    # executing the busy-loop fixture's millions of guest instructions.
    animated = tmp / "demo.ppm"
    demo = run(runner, ROOT / "build/graphics.img", "--ram", 64, "--display", "640x480",
               "--gpu3d", "--steps", 16000, "--capture", animated,
               capture_output=True, timeout=30)
    stats = demo.stderr.decode(errors="replace")
    count = re.search(r"draws=(\d+)", stats)
    if (b"3D" not in demo.stdout or b"!" in demo.stdout or not count or int(count[1]) < 250
            or stats.count("errors=0") != 2 or not animated.read_bytes().startswith(header)):
        raise RuntimeError(f"Timer-driven graphics demo failed: {stats}")
    print(f"Bundled timer-driven 3D demo OK ({count[1]} draws)")
    if whp:
        run(runner,image,"--ram",64,"--gpu3d","--display","640x480",
            "--whp",4,"--expect","3D",timeout=30)
    print("3D guest, texture, indices, movement and scanout OK")


def harmony_session(runner,path,tmp):
    """Exercise the real uncompressed x86-64 phone archive in a disposable overlay."""
    if path.name.lower().endswith((".tar.gz",".tgz")):
        tar=tmp/"OpenHarmony.tar"
        java=Path(os.environ["JAVA_HOME"])/"bin"/("java"+EXE)
        run(java,"-Xmx96m","-cp",tmp,"dev.layer.vm.HarmonyImport",path,tar,timeout=900)
        path=tar
    base=digest(path)
    dest=tmp/"harmony.ppm"
    delta=tmp/"harmony.delta"
    print("Starting OpenHarmony phone",flush=True)
    result=run(runner,path,"--ram",2048,"--cores",2,"--display","720x1280",
               "--gpu","--delta",delta,"--steps",280000000000,"--capture",dest,
               stdout=subprocess.PIPE,timeout=18000)
    log=result.stdout
    raw=dest.read_bytes()
    header=b"P6\n720 1280\n255\n"
    frame=raw[len(header):]
    palette={frame[i:i+3] for i in range(0,len(frame),213)}
    if not (b"bootevent.launcher.ready" in log and b"boot complete now" in log
            and raw.startswith(header) and len(frame)==720*1280*3 and len(palette)>300):
        raise RuntimeError("OpenHarmony desktop was not confirmed")
    if base!=digest(path):
        raise RuntimeError("OpenHarmony archive changed")
    print(f"OpenHarmony boot and 720x1280 display OK. SHA-256 {base}")


def desktop_args(path):
    expected = "bfd1cee02bc4f35db939e69b934ba49a39a378797ce9aee20f6e3e3e728fefbf"
    if digest(path) != expected:
        raise RuntimeError(
            "This session test is for the official Ubuntu Desktop 22.04.5 amd64 ISO"
        )
    # Only skip the guest's full-disc check after verifying the original ISO
    # above. The Snap services stay out of this Live session.
    args = (
        "boot=casper live-media=/dev/vda noprompt fsck.mode=skip plymouth.enable=0 systemd.show_status=1 "
        "systemd.mask=snapd.service systemd.mask=snapd.socket systemd.mask=snapd.seeded.service "
        "systemd.mask=snapd.apparmor.service"
    )
    return args, expected


def desktop_session(runner, path, tmp, whp=False, graphics=False):
    """Check the Live user's GNOME session and the rendered framebuffer."""
    args, expected = desktop_args(path)
    # Use the Live session's own serial prompt. Split the final marker to
    # avoid a false match against the terminal echo.
    command = (
        "until systemctl --user is-active -q graphical-session.target && "
        "journalctl -b _COMM=gnome-shell --no-pager | grep -q 'Registering session with GDM'; "
        "do sleep 5; done; sleep 8; "
        "systemctl --user is-active -q org.gnome.Shell@x11.service && "
        "printf 'LAYER_%s_OK\\n' GNOME\r"
    )
    dest = tmp / "gnome.ppm"
    cpu_args=["--whp",180] if whp else ["--sample",10000000000,"--steps",320000000000,"--cores",2]
    if graphics:
        command=command.replace("printf 'LAYER_", "grep -q virtio_gpu_dri.so /proc/$(pgrep -x gnome-shell|head -1)/maps && printf 'LAYER_")
    print("Starting GNOME on the original Ubuntu Desktop Live ISO", flush=True)
    result = run(
        runner,
        path,
        "--ram",
        2048,
        "--display",
        "1024x768",
        "--cmd",
        args,
        "--upon",
        "ubuntu login:",
        "--keys",
        "ubuntu\r",
        "--upon",
        "ubuntu@ubuntu:~$ ",
        "--keys",
        command,
        "--expect",
        "LAYER_GNOME_OK",
        *cpu_args,
        "--gpu3d" if graphics else "--gpu",
        "--capture",
        dest,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=14400,
    )
    diagnostics=result.stderr.decode(errors="replace")
    print(diagnostics[-1100:])
    if graphics and (not re.search(r"draws=[1-9]\d+",diagnostics)
                     or re.search(r"errors=[1-9]",diagnostics)):
        raise RuntimeError("GNOME 3D commands failed")
    frame = dest.read_bytes()
    header = b"P6\n1024 768\n255\n"
    if not frame.startswith(header) or len(frame) != len(header) + 1024 * 768 * 3:
        raise RuntimeError("Invalid desktop framebuffer")
    pixels = frame[len(header) :]
    # Sample away from the dock and panel to reject text consoles, blank
    # monitors and isolated mouse cursors.
    colors = set()
    for y in range(96, 704, 9):
        for x in range(128, 960, 11):
            i = (y * 1024 + x) * 3
            colors.add(pixels[i : i + 3])
    if len(colors) < 256 or b"LAYER_GNOME_OK" not in result.stdout:
        raise RuntimeError(
            f"GNOME was not confirmed on screen ({len(colors)} sampled colors)"
        )
    if digest(path) != expected:
        raise RuntimeError("The Live ISO changed during boot")
    print(
        f"GNOME X11 session and 1024x768 framebuffer OK ({len(colors)} sampled colors)"
    )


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
        "ubuntu-amd64": 768,
        "ubuntu-arm64": 768,
        "ubuntu-desktop": 2048,
    }.get(arch, 256)
    cmd = [runner, path, "--ram", ram]
    cirros = arch in ("cirros", "cirros-arm64")
    ubuntu = arch in ("ubuntu-amd64", "ubuntu-arm64")
    desktop = arch == "ubuntu-desktop"
    if desktop:
        # The Live medium must be mounted and the real user created. This is
        # an early-boot gate, not evidence of an interactive GNOME session.
        menu = run(runner, path, "--list", stdout=subprocess.PIPE).stdout
        if b"|4|2|ubuntu-desktop|-1|1|/casper/vmlinuz" not in menu:
            raise RuntimeError("Ubuntu Desktop entry missing: " + repr(menu))
        cmd += [
            "--display",
            "1024x768",
            "--steps",
            50000000000,
            "--expect",
            "Found label 'Ubuntu 22.04.5 LTS",
        ]
        expected = [
            b"boot=casper live-media=/dev/vda",
            b"fb0: simpledrmdrmfb",
            b"eGalax Touchscreen",
            b"/scripts/casper-bottom",
            b"Adding live session user",
        ]
    elif ubuntu:
        # Ubuntu Minimal 24.04 keeps vmlinuz on partition 16 and / on 1.
        # No seed image, network, passwords or desktop are required here.
        menu = run(runner, path, "--list", stdout=subprocess.PIPE).stdout
        arch_id = b"4" if arch.endswith("arm64") else b"2"
        options = [row for row in menu.splitlines() if row.startswith(b"disk-16-")]
        if not options or b"|4|" + arch_id + b"|split|1|" not in options[0]:
            raise RuntimeError("Ubuntu kernel/root selection failed: " + repr(menu))
        cmd += ["--steps", 32000000000, "--delta", tmp / f"{arch}.delta"]
        expected = [
            b"root=/dev/vda1",
            b"console=ttyAMA0" if arch.endswith("arm64") else b"console=ttyS0",
        ]
        if full:
            cmd += ["--expect", "ubuntu login:"]
            expected += [b"Ubuntu 24.04", b"ubuntu login:"]
        else:
            cmd += [
                "--entry",
                options[0].split(b"|")[0].decode("ascii"),
                "--root",
                1,
                "--maintenance",
                "--upon",
                "# ",
                "--keys",
                "uname -m\rcat /etc/os-release\r",
                "--expect",
                "UBUNTU_CODENAME=noble",
            ]
            expected += [
                b"aarch64" if arch.endswith("arm64") else b"x86_64",
                b"UBUNTU_CODENAME=noble",
            ]
    elif cirros:
        # Cold boot generates host keys and waits for metadata without a NIC.
        # The work before the login prompt varies significantly between boots.
        cmd += [
            "--steps",
            36000000000,
            "--delta",
            tmp / f"{arch}.delta",
            "--expect",
            "cirros login:",
        ]
        expected = [b"cirros login:", b"initramfs loading root"]
        if arch == "cirros-arm64":
            expected.append(b"console=ttyAMA0")
    elif arch in ("debian", "debian-arm64"):
        cmd += ["--steps", 11000000000, "--expect", "English [*]"]
        expected = [
            b"DEBIAN_FRONTEND=text",
            b"Select a language",
            b"Language:",
            b"English",
        ]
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
        cmd += [
            "--delta",
            tmp / "dos.delta",
            "--keys",
            "1\rn\rver\r",
            "--steps",
            35000000,
        ]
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
        expected = [
            b"Welcome to Alpine Linux",
            arch.encode(),
            b"localhost:~#",
            b"LayerLiveOK",
        ]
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
    result = run(*cmd, stdout=subprocess.PIPE, timeout=2400 if desktop else 1200)
    if ubuntu and any(
        problem in result.stdout
        for problem in (
            b"I/O error",
            b"potential data loss",
            b"Segmentation fault",
            b"Failed to start",
            b"[FAILED]",
            b"emergency mode",
            b"Kernel panic",
        )
    ):
        raise RuntimeError("Ubuntu startup error: " + repr(result.stdout[-512:]))
    if cirros:
        if b"copying initramfs" not in result.stdout or any(
            part not in result.stdout for part in expected
        ):
            raise RuntimeError("CirrOS did not populate the fresh disk")
        result = run(*cmd, stdout=subprocess.PIPE, timeout=1200)
        if b"copying initramfs" in result.stdout:
            raise RuntimeError("CirrOS failed to preserve the root filesystem")
    if (
        any(part not in result.stdout for part in expected)
        or b"Kernel panic" in result.stdout
    ):
        raise RuntimeError("Boot check failed: " + repr(result.stdout[-512:]))
    if base != digest(path):
        raise RuntimeError("The source media changed during the test")
    milestone = "Casper Live mount and user setup" if desktop else "boot"
    print(f"{arch} {milestone} OK. SHA-256 {base}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--runner-only", action="store_true")
    parser.add_argument("--whp",action="store_true",help="Build optional Windows x64 hardware runner")
    parser.add_argument("--gpu3d",action="store_true",help="Test the optional EGL and OpenGL ES 3 path")
    parser.add_argument("--openharmony",type=Path,help="Boot the OpenHarmony x86-64 phone tar or tar.gz")
    parser.add_argument("--android-panel", type=Path, metavar="DIR",
                        help="Check the first visible ARM64 HarmonyOS 4.0 guest frame using local volumes")
    parser.add_argument("--alpine32", type=Path)
    parser.add_argument("--alpine64", type=Path)
    parser.add_argument("--alpine-arm64", type=Path)
    parser.add_argument("--freedos", type=Path)
    parser.add_argument(
        "--android9",
        type=Path,
        help="Android-x86 9.0-r2 x86_64 ISO debug terminal and LFB",
    )
    parser.add_argument(
        "--cirros", type=Path, help="Boot and reboot a CirrOS x86-64 0.6.3 QCOW2"
    )
    parser.add_argument(
        "--cirros-arm64", type=Path, help="Boot and reboot a CirrOS arm64 0.6.3 QCOW2"
    )
    parser.add_argument(
        "--debian",
        type=Path,
        help="Start the Debian 13 amd64 text installer from mini.iso",
    )
    parser.add_argument(
        "--debian-arm64",
        type=Path,
        help="Start the Debian 13 arm64 text installer from mini.iso",
    )
    parser.add_argument(
        "--ubuntu-amd64", type=Path, help="Ubuntu 24.04 Minimal amd64 QCOW2"
    )
    parser.add_argument(
        "--ubuntu-arm64", type=Path, help="Ubuntu 24.04 Minimal arm64 QCOW2"
    )
    parser.add_argument(
        "--ubuntu-desktop",
        type=Path,
        help="Ubuntu Desktop 22.04.5 amd64 ISO through Live user setup",
    )
    parser.add_argument(
        "--full", action="store_true", help="Boot Alpine and Ubuntu through login"
    )
    parser.add_argument(
        "--gnome",
        action="store_true",
        help="Also start the Ubuntu Desktop Live session and verify graphics",
    )
    parser.add_argument(
        "--interact",
        action="store_true",
        help="Measure GNOME touch to scanout on the software CPU with 3D enabled",
    )
    args = parser.parse_args()
    if args.whp and (os.name!="nt" or platform.machine().lower() not in ("amd64","x86_64")):
        parser.error("--whp requires Windows x64")
    if args.android_panel and args.runner_only:
        parser.error("--android-panel requires a boot test")
    if args.gnome and (not args.ubuntu_desktop or args.runner_only):
        parser.error("--gnome requires --ubuntu-desktop and a boot test")
    if args.interact and (not args.ubuntu_desktop or not args.gpu3d or args.runner_only or args.whp):
        parser.error("--interact requires --ubuntu-desktop and --gpu3d without --runner-only or --whp")
    BUILD.mkdir(exist_ok=True)
    runner = BUILD / ("layer-run" + EXE)
    have_runner = any(
        (
            args.runner_only,
            args.gpu3d,
            args.openharmony,
            args.whp,
            args.alpine32,
            args.alpine64,
            args.alpine_arm64,
            args.freedos,
            args.cirros,
            args.cirros_arm64,
            args.debian,
            args.debian_arm64,
            args.android9,
            args.ubuntu_amd64,
            args.ubuntu_arm64,
            args.ubuntu_desktop,
        )
    )
    if have_runner:
        build("tools/runner.cpp", runner, args.sanitize,args.whp)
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
        if args.android_panel:
            root = args.android_panel.resolve()
            files = [root / name for name in ("base", "initrd", "vol0", "vol1", "vol2", "vol3", "vol4")]
            if not files[-1].is_file():
                files[-1] = root / "vol4_gfx.tar"
            for path in files:
                if not path.is_file():
                    raise SystemExit(f"Missing ARM64 Android media: {path}")
            run(test, "--android-panel", *files, cwd=tmp, timeout=7200)
        if have_runner:
            capture_test(runner, tmp)
        if args.gpu3d:
            run(test, "--graphics", cwd=tmp, timeout=120)
            graphics_test(runner,tmp,args.whp)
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
            (args.ubuntu_amd64, "ubuntu-amd64"),
            (args.ubuntu_arm64, "ubuntu-arm64"),
            (args.ubuntu_desktop, "ubuntu-desktop"),
        ):
            if path:
                guest_test(runner, path.resolve(), arch, args.full, tmp)
        if args.gnome:
            desktop_session(runner, args.ubuntu_desktop.resolve(), tmp,args.whp,args.gpu3d)
        if args.interact:
            iso = args.ubuntu_desktop.resolve()
            params, expected = desktop_args(iso)
            interaction = tmp / ("interaction" + EXE)
            build("tests/interaction.cpp", interaction, args.sanitize)
            print("Starting GNOME touch and scanout test", flush=True)
            run(interaction, iso, params, cwd=tmp, timeout=5700)
            if digest(iso) != expected:
                raise RuntimeError("The Live ISO changed during the interaction test")
        if args.openharmony:
            harmony_session(runner,args.openharmony.resolve(),tmp)


if __name__ == "__main__":
    main()

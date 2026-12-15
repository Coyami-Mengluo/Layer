"""Exercise a real, self-built x64 EFI application in a test-only Layer guest.

No firmware dump, vendor image, external EFI file or privileged host API is used.
The test board only implements entry/return and ASCII OutputString on COM1.
"""
import argparse
import os
import struct
import subprocess
import tempfile
from pathlib import Path

from check import BUILD, EXE, HOST, ROOT, digest, guest_test, run, write_direct
from formats import install_iso


def exercise(tmp, runner, alpine=None):
    tools = Path(os.environ["ANDROID_NDK"]).resolve() / "toolchains/llvm/prebuilt" / HOST / "bin"
    clang, lld = [tools / (tool + EXE) for tool in ("clang", "ld.lld")]
    flags = ["-Wall", "-Werror", "-Os", "-ffreestanding", "-fno-stack-protector",
             "-fno-asynchronous-unwind-tables", "-mno-red-zone", "-mno-sse",
             "-mno-mmx", "-fshort-wchar", "-c", ROOT / "tests/guestEfi.c"]
    run(clang, "--target=x86_64-pc-windows-msvc", "-DAPPLICATION", *flags, "-o", "app.obj", cwd=tmp)
    run(lld, "-flavor", "link", "/machine:x64", "/entry:efi_main", "/nodefaultlib",
        "/subsystem:efi_application", "/fixed", "/base:0x400000", "/timestamp:0",
        "/out:bootx64.efi", "app.obj", cwd=tmp)
    app = tmp / "bootx64.efi"
    raw = app.read_bytes()
    optical = tmp / "efi.iso"
    optical.write_bytes(install_iso({"efi": {"boot": {"bootx64.efi": raw}}}))
    for path, label in ((app, b"PE"), (optical, b"UEFI")):
        scan = subprocess.run([runner, path, "--list"], capture_output=True, timeout=8)
        if scan.returncode != 2 or label not in scan.stdout or b"x86-64" not in scan.stdout:
            raise RuntimeError(f"Incorrect native EFI support report: {scan!r}")
        print("Native scan:", " / ".join(scan.stdout.decode().splitlines()))
    run(clang, "--target=x86_64-none-elf", "-fno-pic", *flags, "-o", "board.o", cwd=tmp)
    (tmp / "board.ld").write_text(
        "SECTIONS { . = 0x100200; .text : { *(.entry) *(.text*) } "
        ".rodata : { *(.rodata*) } .data : { *(.data*) } }", encoding="ascii")
    run(lld, "-m", "elf_x86_64", "-T", "board.ld", "--oformat=binary", "board.o",
        "-o", "board.bin", cwd=tmp)
    write_direct(tmp, "Efi", 64, (tmp / "board.bin").read_bytes())
    bad = tmp / "not-an-efi.efi"
    sample = bytearray(raw)
    pe = struct.unpack_from("<I", raw, 60)[0]
    struct.pack_into("<H", sample, pe + 24 + 68, 3)  # ordinary console executable
    bad.write_bytes(sample)
    for mode in ("--interpret", "--jit"):
        for file, marker in ((app, "EFI RETURN OK"), (bad, "EFI REJECT")):
            result = run(runner, tmp / "directEfi.bin", "--initrd", file, "--ram", 64,
                         "--steps", 500000, mode, "--expect", marker,
                         capture_output=True, timeout=10)
            if (b"EFI x64 OutputString OK" in result.stdout) != (file == app):
                raise RuntimeError(result.stdout)
            print(mode, " ".join(result.stdout.decode("utf-8", "replace").split()))

    if alpine:
        from boot_media import ALPINE, member

        sha, kernel, initrd, _ = ALPINE["x86_64"]
        if digest(alpine) != sha:
            raise ValueError("Expected Alpine 3.24.4 virt x86-64")
        with alpine.open("rb") as src:
            (tmp / "kernel.bin").write_bytes(member(src, *kernel))
            (tmp / "initrd.bin").write_bytes(member(src, *initrd))
        # Real PE32+ container. The test EFI entry above only prints a marker,
        # so the Linux shell can only come from direct section boot.
        (tmp / "parts.S").write_text(
            '.section .linux,"dr"\n.incbin "kernel.bin"\n'
            '.section .initrd,"dr"\n.incbin "initrd.bin"\n'
            '.section .cmdline,"dr"\n.asciz "ignored=1"\n', encoding="ascii")
        run(clang, "--target=x86_64-pc-windows-msvc", "-c", "parts.S", "-o", "parts.obj", cwd=tmp)
        run(lld, "-flavor", "link", "/machine:x64", "/entry:efi_main", "/nodefaultlib",
            "/subsystem:efi_application", "/fixed", "/base:0x400000", "/timestamp:0",
            "/out:linux.efi", "app.obj", "parts.obj", cwd=tmp)
        uki = tmp / "linux.efi"
        menu = run(runner, uki, "--list", capture_output=True).stdout
        if b"|4|2|uki|-1|1|.linux + .initrd" not in menu:
            raise RuntimeError(menu)
        guest_test(runner, uki, "x86_64", False, tmp)
        if digest(alpine) != sha:
            raise RuntimeError("Source Alpine ISO changed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--alpine64", type=Path, help="Also boot an unsigned UKI with Alpine Linux")
    args = parser.parse_args()
    runner = BUILD / ("layer-run" + EXE)
    if not runner.exists():
        raise SystemExit("Run python -B tests/check.py --runner-only first")
    with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
        exercise(Path(tmp), runner, args.alpine64)

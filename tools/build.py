"""Build an offline Java + C++ Android application with the stock SDK, NDK and JDK."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
import platform
import secrets
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/"guest"))
BUILD = ROOT / "build"
OUT = ROOT / "dist"
APP = ROOT / "app/src/main"
LOCAL = ROOT / ".local"
WIN = os.name == "nt"
EXE = ".exe" if WIN else ""
HOST = {"Darwin": "darwin", "Linux": "linux", "Windows": "windows"}[platform.system()] + "-x86_64"
TARGETS = {"arm64-v8a": "aarch64", "x86_64": "x86_64"}


def run(*cmd):
    subprocess.run(list(map(str, cmd)), check=True, cwd=ROOT)


def guest_composer(tool):
    # The HAL runs *inside* the 64-bit guest, independent of the host APK ABI.
    data = bytearray()
    for source, name in (("composer", "hwcomposer"), ("gralloc", "gralloc")):
        so = BUILD / (name + ".ranchu.so")
        run(tool / ("clang" + EXE), "--target=aarch64-linux-android29", "-std=c11", "-Oz", "-fPIC",
            "-shared", "-fvisibility=hidden", "-nostartfiles", "-fno-unwind-tables",
            "-fno-asynchronous-unwind-tables", "-Wl,-soname," + so.name,
            "-Wl,--pack-dyn-relocs=android+relr,--use-android-relr-tags,-z,max-page-size=16384",
            "-Wl,-z,noseparate-code,--no-undefined,-s", "-Wall", "-Wextra", "-Wno-unused-parameter",
            "-Werror", f"guest/{source}.c", "-llog", "-ldl", "-o", so)
        entry = tarfile.TarInfo(so.name)
        entry.size = so.stat().st_size
        entry.mode = 0o755
        data.extend(entry.tobuf(tarfile.USTAR_FORMAT))
        data.extend(so.read_bytes())
        data.extend(bytes(-len(data) % 512))
    data.extend(bytes(1024))
    if len(data) > 64 * 1024:
        raise ValueError("Guest display modules exceed 64 KiB")
    body = "\n".join(",".join(map(str, data[i:i+24]))+"," for i in range(0, len(data), 24))
    (BUILD / "layer_composer.inc").write_text(body+"\n", encoding="ascii")


def generate_guest(ndk):
    tool = ndk / "toolchains/llvm/prebuilt" / HOST / "bin"
    guest_composer(tool)
    run(tool / ("clang" + EXE), "--target=i386-none-elf", "-c", "guest/lab.S", "-o", "build/lab.o")
    run(
        tool / ("ld.lld" + EXE),
        "-m",
        "elf_i386",
        "-Ttext=0x7c00",
        "--oformat=binary",
        "build/lab.o",
        "-o",
        "build/lab.bin",
    )
    binary = (BUILD / "lab.bin").read_bytes()
    if len(binary) != 3584 or binary[510:512] != b"\x55\xaa":
        raise ValueError("Layer Lab must be exactly 7 sectors")
    (BUILD / "lab.img").write_bytes(binary.ljust(1474560, b"\x00"))
    # The direct boot loader skips 1024 bytes before loading at 1 MiB.
    run(tool / ("clang" + EXE), "--target=x86_64-none-elf", "-c", "guest/lab64.S", "-o", "build/lab64.o")
    run(
        tool / ("ld.lld" + EXE),
        "-m",
        "elf_x86_64",
        "-Ttext=0xffc00",
        "--oformat=binary",
        "build/lab64.o",
        "-o",
        "build/lab64.img",
    )
    header = (BUILD / "lab64.img").read_bytes()
    if not 4096 <= len(header) <= 8192 or header[0x202:0x206] != b"HdrS":
        raise ValueError("Invalid Layer Lab 64 image")
    run(
        tool / ("clang" + EXE),
        "--target=aarch64-none-elf",
        "-c",
        "guest/labarm.S",
        "-o",
        "build/labarm.o",
    )
    run(
        tool / ("ld.lld" + EXE),
        "-m",
        "aarch64elf",
        "-Ttext=0x40200000",
        "--oformat=binary",
        "build/labarm.o",
        "-o",
        "build/labarm.img",
    )
    arm = (BUILD / "labarm.img").read_bytes()
    if len(arm) != 4096 or arm[56:60] != b"ARM\x64":
        raise ValueError("Invalid Layer Lab ARM64 image")
    from tiles import image
    run(tool / ("clang" + EXE), "--target=x86_64-none-elf", "-DLAYER_TIMER",
        "-c", "guest/graphics.S", "-o", "build/graphics.o")
    run(tool / ("ld.lld" + EXE), "-m", "elf_x86_64", "-Ttext=0x100200", "--oformat=binary",
        "build/graphics.o", "-o", "build/graphics.bin")
    (BUILD / "graphics.img").write_bytes(image((BUILD/"graphics.bin").read_bytes()))


def engine(ndk, abi, profile=False, cpu_profile=False):
    compiler = ndk / "toolchains/llvm/prebuilt" / HOST / "bin" / ("clang++" + EXE)
    dst = BUILD / (abi + ("-cpu" if cpu_profile else "-profile" if profile else "")) / "liblayer.so"
    dst.parent.mkdir(exist_ok=True)
    sources = sorted((ROOT / "engine").glob("*.cpp")) + [APP / "cpp/bridge.cpp"]
    # Each translation unit is compiled to ThinLTO bitcode. Invalidate on
    # toolchain or header changes, including checkouts with older mtimes.
    prefix=hashlib.sha256()
    for path in [Path(__file__),ndk/"source.properties",*sorted((ROOT/"engine").glob("*.h"))]:
        prefix.update(path.name.encode())
        prefix.update(hashlib.sha256(path.read_bytes()).digest())
    common = [compiler, "--target="+TARGETS[abi]+"-linux-android29","-O3","-flto=thin"]
    if profile:
        common.append("-DLAYER_PROFILE")
    if cpu_profile:
        common.append("-DLAYER_CPU_PROFILE")
    cache=dst.parent/"objects"
    cache.mkdir(exist_ok=True)
    def compile_unit(source):
        obj=cache/(source.name+".o")
        tag=cache/(source.name+".sha256")
        fingerprint=prefix.copy()
        fingerprint.update(source.read_bytes())
        extra = []
        if source.name == "arm_boot.cpp":
            fingerprint.update((BUILD / "layer_composer.inc").read_bytes())
            extra = ["-DLAYER_ANDROID_COMPOSER", "-Ibuild"]
        key=fingerprint.hexdigest()
        if not obj.is_file() or not tag.is_file() or tag.read_text("ascii")!=key:
            partial=cache/(source.name+".tmp")
            run(*common, *extra, "-std=c++20","-Wall","-Wextra","-Werror","-fPIC",
                "-fvisibility=hidden","-fstack-protector-strong","-D_FORTIFY_SOURCE=2",
                "-ffunction-sections","-fdata-sections","-fno-ident","-Iengine",
                "-c",source,"-o",partial)
            partial.replace(obj)
            tag.write_text(key,"ascii")
        return obj, key

    with ThreadPoolExecutor(max_workers=min(6,os.cpu_count() or 1)) as pool:
        units=list(pool.map(compile_unit,sources))
    stamp=dst.with_suffix(".sha256")
    key=hashlib.sha256("".join(key for _,key in units).encode()).hexdigest()
    if not dst.is_file() or not stamp.is_file() or stamp.read_text("ascii")!=key:
        partial=dst.with_suffix(".tmp")
        run(*common, "-shared","-static-libstdc++",*(o for o,_ in units),
            "-ldl","-landroid",*(["-llog"] if profile else []),
            "-Wl,-z,max-page-size=16384","-Wl,-z,relro,-z,now",
            "-Wl,--gc-sections","-Wl,-soname,liblayer.so","-Wl,--no-undefined","-Wl,-s",
            "-o",partial)
        partial.replace(dst)
        stamp.write_text(key,"ascii")
    return dst


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--abi", choices=tuple(TARGETS) + ("both",), default="both")
    parser.add_argument("--unsigned", action="store_true")
    parser.add_argument("--profile", action="store_true",
                        help="Diagnostic APK with aggregate per-second LayerPerf counters")
    parser.add_argument("--guest-only", action="store_true")
    parser.add_argument("--cpu-profile", action="store_true",
                        help="Measure two-vCPU alternating slices on ARM64 (implies --profile)")
    args = parser.parse_args()
    if args.cpu_profile:
        if args.abi != "arm64-v8a":
            parser.error("--cpu-profile requires --abi arm64-v8a")
        args.profile = True
    ndk = Path(os.environ["ANDROID_NDK"]).resolve()
    BUILD.mkdir(exist_ok=True)
    generate_guest(ndk)
    if args.guest_only:
        return
    sdk = Path(os.environ["ANDROID_HOME"]).resolve()
    java = Path(os.environ["JAVA_HOME"]).resolve() / "bin"
    tools = sdk / "build-tools" / "35.0.0"
    api = sdk / "platforms/android-35/android.jar"
    aapt = tools / ("aapt2" + EXE)
    abis = list(TARGETS) if args.abi == "both" else [args.abi]
    libs = [(abi, engine(ndk, abi, args.profile, args.cpu_profile)) for abi in abis]
    OUT.mkdir(exist_ok=True)
    from tempfile import TemporaryDirectory

    with TemporaryDirectory(dir=BUILD) as tmp:
        tmp = Path(tmp)
        classes = tmp / "classes"
        classes.mkdir()
        manifest = APP / "AndroidManifest.xml"
        if args.profile:
            data = manifest.read_text("utf-8")
            start = data.index('android:versionName="') + len('android:versionName="')
            end = data.index('"', start)
            manifest = tmp / "AndroidManifest.xml"
            suffix = "-cpu" if args.cpu_profile else "-profile"
            manifest.write_text(data[:end] + suffix + data[end:], encoding="utf-8")
        run(aapt, "compile", "--dir", APP / "res", "-o", tmp / "res.zip")
        run(
            aapt,
            "link",
            "-I",
            api,
            "--manifest",
            manifest,
            "-o",
            tmp / "bundle.apk",
            "--java",
            tmp / "java",
            tmp / "res.zip",
        )
        run(
            java / ("javac" + EXE),
            "-J-Duser.language=en",
            "-encoding",
            "UTF-8",
            "-source",
            "8",
            "-target",
            "8",
            "-bootclasspath",
            os.pathsep.join([str(tools / "core-lambda-stubs.jar"), str(api)]),
            "-proc:none",
            "-g:source,lines",
            "-d",
            classes,
            *sorted((APP / "java").rglob("*.java")),
            *sorted((tmp / "java").rglob("*.java")),
        )
        run(java / ("jar" + EXE), "cf", tmp / "app.jar", "-C", classes, ".")
        run(
            java / ("java" + EXE),
            "-cp",
            tools / "lib/d8.jar",
            "com.android.tools.r8.D8",
            "--release",
            "--min-api",
            "29",
            "--lib",
            api,
            "--output",
            tmp,
            tmp / "app.jar",
        )
        with zipfile.ZipFile(tmp / "bundle.apk", "a") as z:
            z.write(tmp / "classes.dex", "classes.dex", zipfile.ZIP_DEFLATED)
            z.write(BUILD / "lab.bin", "assets/lab.bin", zipfile.ZIP_DEFLATED)
            z.write(BUILD / "lab64.img", "assets/lab64.bin", zipfile.ZIP_DEFLATED)
            z.write(BUILD / "labarm.img", "assets/labarm.bin", zipfile.ZIP_DEFLATED)
            z.write(BUILD / "graphics.img", "assets/graphics.bin", zipfile.ZIP_DEFLATED)
            z.write(ROOT / "LICENSE", "assets/LICENSE", zipfile.ZIP_DEFLATED)
            z.write(
                ndk / "toolchains/llvm/prebuilt" / HOST / "NOTICE",
                "assets/LLVM-NOTICE",
                zipfile.ZIP_DEFLATED,
            )
            for abi, path in libs:
                z.write(path, "lib/" + abi + "/liblayer.so", zipfile.ZIP_STORED)
        unsigned = BUILD / ("Layer-profile-unsigned.apk" if args.profile else "Layer-unsigned.apk")
        run(tools / ("zipalign" + EXE), "-f", "-P", "16", "4", tmp / "bundle.apk", unsigned)
    if args.unsigned:
        print(unsigned)
        return
    LOCAL.mkdir(mode=0o700, exist_ok=True)
    store = LOCAL / "layer.p12"
    password = LOCAL / "signing.pass"
    if not store.exists() and not password.exists():
        with password.open("x", encoding="ascii") as f:
            f.write(secrets.token_hex(32))
        password.chmod(0o600)
        run(
            java / ("keytool" + EXE),
            "-genkeypair",
            "-keystore",
            store,
            "-alias",
            "layer",
            "-storetype",
            "PKCS12",
            "-storepass:file",
            password,
            "-keyalg",
            "RSA",
            "-keysize",
            "3072",
            "-validity",
            "10000",
            "-dname",
            "CN=Layer Local Build",
        )
    if not store.exists() or not password.exists():
        raise RuntimeError("Local signing pair incomplete")
    signer = [java / ("java" + EXE), "-jar", tools / "lib/apksigner.jar"]
    apk = OUT / ("Layer" + ("-cpu" if args.cpu_profile else "-profile" if args.profile else "") + ("" if args.abi == "both" else "-" + args.abi) + ".apk")
    run(
        *signer,
        "sign",
        "--ks",
        store,
        "--ks-key-alias",
        "layer",
        "--ks-pass",
        "file:" + str(password),
        "--v4-signing-enabled",
        "false",
        "--out",
        apk,
        unsigned,
    )
    run(*signer, "verify", "--verbose", apk)
    run(tools / ("zipalign" + EXE), "-c", "-P", "16", "4", apk)
    digest = hashlib.sha256(apk.read_bytes()).hexdigest()
    (OUT / (apk.name + ".sha256")).write_text(digest + "  " + apk.name + "\n", encoding="ascii")
    print(apk.name, apk.stat().st_size, digest)


if __name__ == "__main__":
    try:
        main()
    except (subprocess.CalledProcessError, KeyError) as exc:
        print("Build failed:", exc, file=sys.stderr)
        sys.exit(1)

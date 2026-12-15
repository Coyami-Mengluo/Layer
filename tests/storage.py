"""Offline storage checks. Add --benchmark, or --engine /path/to/baseline/engine for A/B."""

import argparse
import hashlib
import os
import struct
import tempfile
from pathlib import Path

from check import EXE, ROOT, compiler, run
from formats import compressed, qcow2


def small_clusters():
    """512-byte clusters, L1 spans two pages, 65+ L2 pages including a short tail."""
    size, count = 512, 519
    # Header, refcount table, five refcount blocks, nine L1 clusters, data, L2.
    data = bytearray((16 + 2 * count) * size)
    struct.pack_into(">IIQIIQIIQQI", data, 0, 0x514649FB, 3, 0, 0, 9,
                     count * 64 * size, 0, count, 7 * size, size, 1)
    struct.pack_into(">QQQII", data, 72, 0, 0, 0, 4, 104)
    for i in range(5):
        struct.pack_into(">Q", data, size + i * 8, (2 + i) * size)
    for i in range(len(data) // size):
        struct.pack_into(">H", data, 2 * size + i * 2, 1)
    for i in range(count):
        pos, table = (16 + i) * size, (16 + count + i) * size
        struct.pack_into(">Q", data, 7 * size + i * 8, table | (1 << 63))
        struct.pack_into(">QQ", data, table, pos | (1 << 63), 1)
        struct.pack_into("<I", data, pos, i + 1)
    return data


def fixtures(folder, runs=False):
    size = 65536
    # Mix runs, overlapping matches, non-overlapping matches and noise.
    data = bytearray()
    for i in range(80 * 16):
        period = 1 if runs else (1, 7, 1703, 4096)[i % 4]
        pattern = bytes([1 + i % 251]) + hashlib.shake_128(struct.pack("<I", i)).digest(period - 1)
        data.extend((pattern * (4096 // period + 1))[:4096])
    (folder / "base.raw").write_bytes(data)
    (folder / "base.qcow2").write_bytes(qcow2(data))
    packed = compressed(data)
    (folder / "packed.qcow2").write_bytes(packed)
    # Neighboring good, reserved-bit and broken DEFLATE descriptors share a page.
    struct.pack_into(">Q", packed, 4 * size + 8 * 65, 1 << 57)
    desc = struct.unpack_from(">Q", packed, 4 * size + 8 * 66)[0]
    packed[desc & ((1 << 54) - 1)] = 7
    (folder / "broken.qcow2").write_bytes(packed)
    (folder / "small.qcow2").write_bytes(small_clusters())
    with (folder / "target.raw").open("wb") as file:
        file.truncate(len(data))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, default=ROOT / "engine")
    parser.add_argument("--benchmark", action="store_true")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--runs", action="store_true", help="repeat one byte per 4 KiB page")
    args = parser.parse_args()
    flags = ["-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                  "-fno-omit-frame-pointer"]
    elif os.name == "nt":
        flags += ["-static"]
    sources = ["media.cpp", "inflate.cpp", "partition.cpp", "openharmony.cpp", "packages.cpp"]
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        binary = folder / ("storage" + EXE)
        run(compiler(), *flags, "-I", args.engine, *(args.engine / f for f in sources),
            ROOT / "tests/storage.cpp", "-o", binary)
        fixtures(folder, args.runs)
        run(binary, *(["--benchmark"] if args.benchmark else []), cwd=folder)


if __name__ == "__main__":
    main()

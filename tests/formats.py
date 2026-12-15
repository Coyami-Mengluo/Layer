"""Synthetic test containers. All functions take bytes. No OS images are distributed."""

import struct
from pathlib import Path


def android_boot(kernel, ramdisk, version=4, page=4096):
    """Synthetic AOSP boot image, without any board payloads, device keys or scripts."""
    if version >= 3:
        page = 4096
    header = bytearray(page)
    struct.pack_into("<8sI", header, 0, b"ANDROID!", len(kernel))
    struct.pack_into("<I", header, 40, version)
    if version >= 3:
        struct.pack_into("<III", header, 12, len(ramdisk), 0, 1584 if version == 4 else 1580)
    else:
        struct.pack_into("<I", header, 16, len(ramdisk))
        struct.pack_into("<I", header, 36, page)
        if version == 1:
            struct.pack_into("<I", header, 1644, 1648)
    for part in [kernel, ramdisk]:
        header.extend(part)
        header.extend(bytes(-len(part) % page))
    return header


def qcow2(blob, version=3):
    """Standalone standard-layout image for small test disks, sparse for zero clusters."""
    size = 65536
    if not 512 <= len(blob) <= size * (size // 8) or len(blob) % 512:
        raise ValueError("expected a small sector-aligned image")
    data = bytearray(5 * size)
    # One header, refcount table, refcount block, L1 and L2.
    struct.pack_into(
        ">IIQIIQIIQQIIQ",
        data,
        0,
        0x514649FB,
        version,
        0,
        0,
        16,
        len(blob),
        0,
        1,
        3 * size,
        size,
        1,
        0,
        0,
    )
    if version == 3:
        struct.pack_into(">QQQII", data, 72, 0, 0, 0, 4, 104)
    struct.pack_into(">Q", data, size, 2 * size)
    struct.pack_into(">Q", data, 3 * size, 4 * size | (1 << 63))
    for i in range(0, len(blob), size):
        chunk = blob[i : i + size]
        if not any(chunk):
            continue
        struct.pack_into(">Q", data, 4 * size + 8 * (i // size), len(data) | (1 << 63))
        data.extend(chunk.ljust(size, b"\x00"))
    for i in range(len(data) // size):
        struct.pack_into(">H", data, 2 * size + 2 * i, 1)
    return data


def compressed(blob, fixed=False):
    """Use an independent encoder for tests. No compression library is linked to Layer."""
    import zlib

    size = 65536
    result = qcow2(bytes(len(blob)))
    result.extend(bytes(17))
    for off in range(0, len(blob), size):
        chunk = blob[off : off + size].ljust(size, b"\0")
        if not any(chunk):
            continue
        strategy = zlib.Z_FIXED if fixed else zlib.Z_DEFAULT_STRATEGY
        encoder = zlib.compressobj(6, zlib.DEFLATED, -12, 8, strategy)
        payload = encoder.compress(chunk) + encoder.flush()
        sectors = ((len(result) & 511) + len(payload) - 1) // 512
        entry = (1 << 62) | (sectors << 54) | len(result)
        struct.pack_into(">Q", result, 4 * size + (off // size) * 8, entry)
        result.extend(payload)
    result.extend(bytes(-len(result) % size))
    for i in range(len(result) // size):
        struct.pack_into(">H", result, 2 * size + 2 * i, 1)
    return result


def eltorito(blob):
    size = 2048
    first = 24
    if len(blob) != 1474560:
        raise ValueError("expected a 1.44 MB boot floppy")
    result = bytearray(first * size) + blob
    for i, tag in enumerate([1, 0, 255]):
        p = (16 + i) * size
        result[p : p + 7] = bytes([tag]) + b"CD001\x01"
    p = 16 * size
    result[p + 8 : p + 40] = b"LAYER".ljust(32)
    result[p + 40 : p + 72] = b"LAYER_LAB".ljust(32)
    for off, v, fmt in (
        (80, len(result) // size, "I"),
        (120, 1, "H"),
        (124, 1, "H"),
        (128, size, "H"),
        (132, 10, "I"),
    ):
        struct.pack_into("<" + fmt, result, p + off, v)
        struct.pack_into(">" + fmt, result, p + off + struct.calcsize(fmt), v)
    struct.pack_into("<I", result, p + 140, 19)
    struct.pack_into(">I", result, p + 148, 20)
    for j, endian in enumerate("<>"):
        struct.pack_into(endian + "BBIHBB", result, (19 + j) * size, 1, 0, 21, 1, 0, 0)

    def record(name):
        b = bytearray(34)
        b[0] = 34
        b[25] = 2
        b[32] = 1
        b[33] = name
        for off, v in ((2, 21), (10, 2048)):
            struct.pack_into("<I", b, off, v)
            struct.pack_into(">I", b, off + 4, v)
        b[28] = 1
        b[31] = 1
        return b

    result[p + 156 : p + 190] = record(0)
    result[21 * size : 21 * size + 68] = record(0) + record(1)
    p = 17 * size
    result[p + 7 : p + 30] = b"EL TORITO SPECIFICATION"
    struct.pack_into("<I", result, p + 71, 22)
    p = 22 * size
    result[p] = 1
    result[p + 30 : p + 32] = b"\x55\xaa"
    struct.pack_into(
        "<H", result, p + 28, -sum(struct.unpack_from("<16H", result, p)) & 65535
    )
    struct.pack_into("<BBHHHI", result, p + 32, 0x88, 2, 0, 0, 1, first)
    return result


def install_iso(entries, *, tail=None):
    """Create an ISO fixture. An optional (name, byte count) tail is streamed by the caller."""
    size = 2048
    image = bytearray(19 * size)

    def both(buf, off, value, n=4):
        buf[off : off + 2 * n] = value.to_bytes(n, "little") + value.to_bytes(n, "big")

    def record(name, sector, length, folder=False):
        rec = bytearray((34 + len(name)) & ~1)
        rec[0] = len(rec)
        both(rec, 2, sector)
        both(rec, 10, length)
        rec[25] = 2 if folder else 0
        both(rec, 28, 1, 2)
        rec[32] = len(name)
        rec[33 : 33 + len(name)] = name
        return rec

    def directory(files, parent):
        here = len(image) // size
        image.extend(bytes(size))
        children = record(b"\0", here, size, True) + record(b"\1", parent, size, True)
        for name, value in files.items():
            key = name.upper().encode("ascii")
            if isinstance(value, dict):
                children.extend(record(key, directory(value, here), size, True))
            else:
                children.extend(record(key + b";1", len(image) // size, len(value)))
                image.extend(value)
                image.extend(bytes(-len(value) % size))
        if here == 19 and tail:
            name, length = tail
            children.extend(record(name.upper().encode("ascii") + b";1", len(image) // size, length))
        if len(children) > size:
            raise ValueError("directory too large")
        image[here * size : here * size + len(children)] = children
        return here

    root = directory(entries, 19)
    p = 16 * size
    image[p : p + 7] = b"\1CD001\1"
    image[p + 40 : p + 72] = b"LAYER_TEST".ljust(32)
    both(image, p + 80, len(image) // size + ((tail[1] + size - 1) // size if tail else 0))
    both(image, p + 120, 1, 2)
    both(image, p + 124, 1, 2)
    both(image, p + 128, size, 2)
    image[p + 156 : p + 190] = record(b"\0", root, size, True)
    image[p + size : p + size + 7] = b"\xffCD001\1"
    return image


def pe_header(machine, offset=128):
    """Minimal DOS and PE signatures for architecture detection."""
    file = bytearray(512)
    file[:2] = b"MZ"
    struct.pack_into("<I", file, 0x3C, offset)
    if offset == 128:
        struct.pack_into("<IH", file, offset, 0x4550, machine)
    return file


def uki(kernel, initrd, machine=0x8664):
    """Minimal unsigned PE32+ layout for testing direct Linux section selection."""
    data = pe_header(machine)
    data.extend(bytes(512))
    off = 128
    opt = off + 24
    sections = [(b".text", b"\xc3"), (b".linux", kernel)]
    if initrd:
        sections.append((b".initrd", initrd))
    struct.pack_into("<H", data, off + 6, len(sections))
    struct.pack_into("<HH", data, off + 20, 240, 0x23)
    struct.pack_into("<H", data, opt, 0x20B)
    struct.pack_into("<I", data, opt + 16, 4096)
    struct.pack_into("<QII", data, opt + 24, 0x400000, 4096, 512)
    struct.pack_into("<I", data, opt + 60, len(data))
    struct.pack_into("<H", data, opt + 68, 10)
    struct.pack_into("<I", data, opt + 108, 16)
    virt = 4096
    for index, (name, blob) in enumerate(sections):
        raw = (len(blob) + 511) & ~511
        row = opt + 240 + index * 40
        struct.pack_into("<8sIIII", data, row, name, len(blob), virt, raw, len(data))
        struct.pack_into("<I", data, row + 36, 0x60000020 if index == 0 else 0x40000040)
        data.extend(blob.ljust(raw, b"\x00"))
        virt += (len(blob) + 4095) & ~4095
    struct.pack_into("<I", data, opt + 56, virt)
    return data


def linux_disk(kernel, table="gpt", extents=True, mounts=None, desktop_release=None):
    """Minimal ext metadata exercised by the reader. This is not a mountable OS."""
    import binascii

    block = 1024
    sector = 2048 if table else 0
    vol = bytearray(3 * 1024 * 1024)
    sb = block
    for off, val in (
        (0, 32),
        (4, len(vol) // block),
        (20, 1),
        (32, len(vol) // block),
        (40, 32),
        (76, 1),
        (96, 66 if extents else 2),
    ):
        struct.pack_into("<I", vol, sb + off, val)
    struct.pack_into("<H", vol, sb + 56, 0xEF53)
    struct.pack_into("<H", vol, sb + 88, 128)
    struct.pack_into("<I", vol, 2 * block + 8, 5)

    def inode(num, mode, length, runs):
        node = 5 * block + 128 * (num - 1)
        struct.pack_into("<H", vol, node, mode)
        struct.pack_into("<I", vol, node + 4, length)
        if extents:
            struct.pack_into("<I", vol, node + 32, 0x80000)
            struct.pack_into("<HHHHI", vol, node + 40, 0xF30A, len(runs), 4, 0, 0)
            idx = 0
            for i, (start, count) in enumerate(runs):
                struct.pack_into("<IHHI", vol, node + 52 + 12 * i, idx, count, 0, start)
                idx += count
        else:
            idx = 0
            for start, count in runs:
                for i in range(count):
                    struct.pack_into("<I", vol, node + 40 + idx * 4, start + i)
                    idx += 1

    def entry(where, num, name, is_dir=False):
        struct.pack_into(
            "<IHBB", vol, where * block, num, block, len(name), 2 if is_dir else 1
        )
        vol[where * block + 8 : where * block + 8 + len(name)] = name

    inode(2, 0x41ED, block, [(10, 1)])
    inode(11, 0x41ED, block, [(12, 1)])
    entry(10, 11, b"boot", True)
    entry(12, 12, b"vmlinuz-layer")
    if not 2 * block <= len(kernel) <= 12 * block:
        raise ValueError("expected a small, fragmented kernel fixture")
    tail = len(kernel) - block
    inode(12, 0x81A4, len(kernel), [(17, 1), (32, (tail + block - 1) // block)])
    vol[17 * block : 18 * block] = kernel[:block]
    vol[32 * block : 32 * block + tail] = kernel[block:]

    def directory(where, items):
        at = where * block
        vol[at : at + block] = bytes(block)
        for i, (num, name, kind) in enumerate(items):
            width = (where + 1) * block - at if i + 1 == len(items) else 32
            struct.pack_into("<IHBB", vol, at, num, width, len(name), kind)
            vol[at + 8 : at + 8 + len(name)] = name
            at += width

    if desktop_release is not None:
        directory(10, [(11, b"boot", 2), (13, b"usr", 2), (14, b"etc", 2)])
        directory(12, [(12, b"vmlinuz-layer", 1), (18, b"initrd.img-layer", 1)])
        for n in (13, 14, 15):
            inode(n, 0x41ED, block, [(n, 1)])
        directory(13, [(13, b".", 2)])
        directory(14, [(15, b"gdm3", 2), (16, b"lsb-release", 1)])
        directory(15, [(17, b"custom.conf", 1)])
        inode(16, 0x81A4, len(desktop_release), [(19, 5)])
        vol[19 * block : 19 * block + len(desktop_release)] = desktop_release
        inode(17, 0x81A4, 1, [(16, 1)])
        inode(18, 0x81A4, 1024, [(18, 1)])
    if not table:
        return vol
    if mounts is not None:
        # A standalone /boot (partition 16) plus / (partition 1), like
        # Ubuntu Minimal. Two kernel inodes exercise numeric version ranking.
        def identify(label, tag):
            vol[sb + 104 : sb + 120] = bytes([tag]) * 16
            vol[sb + 120 : sb + 136] = label.ljust(16, b"\0")

        identify(b"BOOT", 0xBB)
        directory(10, [(12, b"vmlinuz-6.9", 1), (13, b"vmlinuz-6.10", 1)])
        inode(13, 0x81A4, len(kernel), [(48, (len(kernel) + block - 1) // block)])
        vol[48 * block : 48 * block + len(kernel)] = kernel
        boot = bytes(vol)
        identify(b"ROOT", 0xAA)
        directory(10, [(11, b"etc", 2), (13, b"boot", 2), (14, b"usr", 2)])
        directory(12, [(12, b"fstab", 1)])
        for n in (13, 14):
            inode(n, 0x41ED, block, [(n, 1)])
            directory(n, [(n, b".", 2)])
        inode(12, 0x81A4, len(mounts), [(17, 1)])
        vol[17 * block : 17 * block + len(mounts)] = mounts
    else:
        boot = b""
    disk = bytearray(sector * 512) + vol + boot + bytearray(64 * 512)
    disk[510:512] = b"\x55\xaa"
    size = len(disk) // 512
    if table == "mbr":
        disk[450] = 0x83
        struct.pack_into("<II", disk, 454, sector, len(vol) // 512)
        return disk
    disk[450] = 0xEE
    struct.pack_into("<II", disk, 454, 1, size - 1)
    disk[1024:1040] = bytes.fromhex("af3dc60f838472478e793d69d8477de4")
    disk[1040:1056] = bytes(range(16))
    struct.pack_into("<QQ", disk, 1056, sector, sector + len(vol) // 512 - 1)
    if boot:
        second = 1024 + 15 * 128
        disk[second : second + 16] = disk[1024:1040]
        disk[second + 16 : second + 32] = bytes(range(16, 32))
        first = sector + len(vol) // 512
        struct.pack_into("<QQ", disk, second + 32, first, first + len(boot) // 512 - 1)
    entries = binascii.crc32(disk[1024 : 1024 + 128 * 128])
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII",
        disk,
        512,
        b"EFI PART",
        65536,
        92,
        0,
        0,
        1,
        size - 1,
        34,
        size - 34,
        bytes(range(16)),
        2,
        128,
        128,
        entries,
    )
    struct.pack_into("<I", disk, 528, binascii.crc32(disk[512:604]))
    return disk


if __name__ == "__main__":
    folder = Path(__file__).resolve().parents[1] / "build"
    raw = (folder / "lab.img").read_bytes()
    (folder / "LayerLab.qcow2").write_bytes(qcow2(raw))
    (folder / "LayerLab.iso").write_bytes(eltorito(raw))

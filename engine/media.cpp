#include "media.h"
#include "partition.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace layer {
namespace {
#ifdef _WIN32
#define layer_seek _fseeki64
#define layer_tell _ftelli64
#else
#define layer_seek fseeko
#define layer_tell ftello
#endif
void checkRange(u64 length, u64 at, u64 n) {
    if (at > length || n > length - at)
        throw Error("镜像不完整或地址越界");
}

u32 be32(const u8* p) {
    return (u32(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

u64 be64(const u8* p) {
    return (u64(be32(p)) << 32) | be32(p + 4);
}
} // namespace

File::File(const std::string& p, const char* mode) {
    f.reset(std::fopen(p.c_str(), mode));
    if (!f || layer_seek(f.get(), 0, SEEK_END))
        throw Error("无法打开磁盘文件");
    auto end = layer_tell(f.get());
    if (end < 0)
        throw Error("无法读取文件长度");
    size = u64(end);
}

void File::read(u64 at, void* dst, size_t n) const {
    checkRange(size, at, n);
    if (layer_seek(f.get(), i64(at), SEEK_SET) || std::fread(dst, 1, n, f.get()) != n)
        throw Error("磁盘读取失败");
}

void File::write(u64 at, const void* src, size_t n) {
    if (at > size || n > UINT64_MAX - at || layer_seek(f.get(), i64(at), SEEK_SET) ||
        std::fwrite(src, 1, n, f.get()) != n)
        throw Error("写入失败，请检查可用空间");
    size = std::max(size, at + n);
}

void File::flush() {
    if (std::fflush(f.get()))
        throw Error("无法保存磁盘更改");
}

void File::sync() {
    flush();
#ifdef _WIN32
    if (_commit(_fileno(f.get())) != 0)
#else
    if (fsync(fileno(f.get())) != 0)
#endif
        throw Error("无法同步文件，请检查存储空间");
}

Image::Image(const std::string& p) : file(p), length(file.size) {
    if (length < 512)
        throw Error("文件过小，无法作为启动镜像");
    u8 h[104];
    file.read(0, h, sizeof h);
    if (be32(h) == 0x514649fbU)
        header(h);
}

void Image::header(const u8* h) {
    const u32 v = be32(h + 4);
    if (v != 2 && v != 3)
        throw Error("仅支持 QCOW2 v2 和 v3");
    if (be64(h + 8) || be32(h + 16))
        throw Error("请先合并 QCOW2 快照与基础磁盘");
    if (be32(h + 32))
        throw Error("请先导出未加密的 QCOW2");
    bits = be32(h + 20);
    if (bits < 9 || bits > 21)
        throw Error("无效的 QCOW2 簇大小");
    if (v == 3 && (be64(h + 72) != 0 || be32(h + 100) < 104 || be32(h + 100) > (1u << bits)))
        throw Error("请使用独立、完整的标准 QCOW2");
    mask = (1ULL << bits) - 1;
    length = be64(h + 24);
    l1Count = be32(h + 36);
    l1 = be64(h + 40);
    if (length < 512 || length > (1ULL << 42) || !l1 || (l1 & mask) || !l1Count ||
        ((length - 1) >> (bits * 2 - 3)) >= l1Count)
        throw Error("QCOW2 目录无效");
    checkRange(file.size, l1, 8 * l1Count);
}

u64 Image::table(u64 at, bool data) {
    u8 buf[8];
    file.read(at, buf, 8);
    u64 d = be64(buf);
    if (d & (1ULL << 62)) {
        if (!data || (d >> 63))
            throw Error("QCOW2 压缩表项无效");
        return d;
    }
    if (d & 0x3f00000000000000ULL)
        throw Error("QCOW2 表项无效");
    return d & 0x00ffffffffffffffULL;
}

const Bytes& Image::decompress(u64 key) {
    for (const auto& c : recent)
        if (c.tag == key)
            return c.bytes;
    const unsigned shift = 62 - (bits - 8);
    const u64 position = key & ((1ULL << shift) - 1);
    const u64 sectors = 1 + ((key & ((1ULL << 62) - 1)) >> shift);
    const u64 length = sectors * 512 - (position & 511);
    if (position <= mask || position >= file.size || length > 2 * (mask + 1))
        throw Error("QCOW2 压缩范围无效");
    Bytes src(size_t(std::min(file.size - position, length)));
    file.read(position, src.data(), src.size());
    auto& out = recent[next++ % recent.size()];
    out.bytes = inflateCluster(src, size_t(mask + 1));
    out.tag = key;
    return out.bytes;
}

void Image::read(u64 at, void* dst, size_t n) {
    checkRange(length, at, n);
    if (!bits) {
        file.read(at, dst, n);
        return;
    }
    auto* out = static_cast<u8*>(dst);
    while (n) {
        const size_t chunk = std::min<u64>(n, mask + 1 - (at & mask));
        const u64 l2 = table(l1 + 8 * (at >> (2 * bits - 3)));
        if (l2 & mask)
            throw Error("QCOW2 二级表无效");
        u64 pos = 0;
        if (l2) {
            checkRange(file.size, l2, mask + 1);
            pos = table(l2 + (((at >> bits) * 8) & mask), true);
            if (!(pos & (1ULL << 62))) {
                if (pos & 1)
                    pos = 0;
                if (pos & mask)
                    throw Error("QCOW2 数据块无效");
            }
        }
        if (pos & (1ULL << 62))
            std::memcpy(out, decompress(pos).data() + (at & mask), chunk);
        else if (pos)
            file.read(pos + (at & mask), out, chunk);
        else
            std::memset(out, 0, chunk);
        at += chunk;
        out += chunk;
        n -= chunk;
    }
}

Bytes Image::read(u64 at, size_t n) {
    checkRange(length, at, n);
    if (n > 128 * 1024 * 1024)
        throw Error("单次读取超出内存上限");
    Bytes r(n);
    read(at, r.data(), n);
    return r;
}

// Each record stores one page and its base index. An interrupted index write is
// detected, not treated as a different page. Original images are always immutable.
Disk::Disk(Image& img, const std::string& path) : base(img) {
    if (path.empty())
        return;
    FILE* probe = std::fopen(path.c_str(), "rb");
    if (!probe && errno != ENOENT)
        throw Error("无法读取差分盘");
    if (probe)
        std::fclose(probe);
    delta = std::make_unique<File>(path, probe ? "r+b" : "w+b");
    u8 header[16] = {'L', 'Y', 'R', 'D', 1, 0, 0, 0};
    put64(header + 8, size());
    if (!delta->size) {
        delta->write(0, header, 16);
        delta->flush();
        return;
    }
    u8 rec[16];
    delta->read(0, rec, 16);
    if (std::memcmp(header, rec, 16) || (delta->size - 16) % (Page + 8))
        throw Error("差分盘不完整，原镜像仍在");
    if ((delta->size - 16) / (Page + 8) > 1048576)
        throw Error("差分盘过大");
    for (u64 at = 16; at < delta->size; at += Page + 8) {
        delta->read(at, rec, 8);
        u32 number = le32(rec);
        if (le32(rec + 4) != ~number || u64(number) * Page >= size() ||
            !map.emplace(number, at + 8).second)
            throw Error("差分盘索引不正确");
    }
}

void Disk::read(u64 at, void* dst, size_t n) {
    checkRange(size(), at, n);
    u8* out = static_cast<u8*>(dst);
    if (map.empty()) {
        base.read(at, dst, n);
        return;
    }
    while (n) {
        u32 within = at % Page;
        size_t chunk = std::min<size_t>(n, Page - within);
        auto it = map.find(u32(at / Page));
        if (it != map.end())
            delta->read(it->second + within, out, chunk);
        else
            base.read(at, out, chunk);
        out += chunk;
        at += chunk;
        n -= chunk;
    }
}

void Disk::write(u64 at, const void* src, size_t n) {
    checkRange(size(), at, n);
    if (!delta)
        throw Error("此介质为只读");
    auto* in = static_cast<const u8*>(src);
    while (n) {
        u32 page = at / Page, within = at % Page;
        size_t chunk = std::min<size_t>(n, Page - within);
        auto it = map.find(page);
        if (it == map.end()) {
            if (map.size() >= 1048576)
                throw Error("差分盘已达到 4 GiB 上限");
            u8 bytes[Page + 8] = {};
            u64 start = at - within;
            put32(bytes, page);
            put32(bytes + 4, ~page);
            base.read(start, bytes + 8, std::min<u64>(Page, size() - start));
            std::memcpy(bytes + 8 + within, in, chunk);
            u64 next = delta->size;
            delta->write(next, bytes, sizeof bytes);
            map[page] = next + 8;
        } else
            delta->write(it->second + within, in, chunk);
        in += chunk;
        at += chunk;
        n -= chunk;
    }
    flush();
}

void Disk::flush() {
    if (delta)
        delta->flush();
}

void Disk::sync() {
    if (delta)
        delta->sync();
}

namespace {
struct Record {
    Region data;
    std::string name;
    bool directory;
};

bool same(const u8* h, const char* text) {
    return !std::memcmp(h, text, std::strlen(text));
}

Region extent(const u8* entry) {
    return {u64(le32(entry + 2)) * 2048, le32(entry + 10)};
}

std::vector<Record> list(Image& img, Region dir) {
    std::vector<Record> entries;
    if (dir.bytes == 0 || dir.bytes > 2 * 1024 * 1024)
        return entries;
    Bytes data = img.read(dir.start, dir.bytes);
    for (size_t i = 0; i < data.size() && entries.size() < 4096;) {
        auto p = data.data() + i;
        if (!*p) {
            i = (i + 2048) & ~size_t(2047);
            continue;
        }
        if (*p < 34 || *p > data.size() - i || p[32] > *p - 33)
            break;
        if (p[32] && p[33] > 1) {
            std::string s(reinterpret_cast<const char*>(p + 33), p[32]);
            s = s.substr(0, s.find(';'));
            for (auto& ch : s)
                ch = char(std::tolower((unsigned char)ch));
            if (!s.empty() && s.back() == '.')
                s.pop_back();
            Region r = extent(p);
            if (r.start <= img.size() && r.bytes <= img.size() - r.start)
                entries.push_back({r, s, (p[25] & 2) != 0});
        }
        i += *p;
    }
    return entries;
}

bool kernelImage(Image& img, Region r, Boot& b) {
    if (r.bytes < 4096 || r.bytes > 64 * 1024 * 1024)
        return false;
    auto h = img.read(r.start, 1024);
    if (!same(&h[0x202], "HdrS"))
        return false;
    if (le16(&h[0x206]) < 0x203 || !(h[0x211] & 1)) {
        b.kind = Boot::Unsupported;
        b.detail = "内核需要新版 Linux 启动协议";
        return true;
    }
    if (le16(&h[0x206]) >= 0x20c && (le16(&h[0x236]) & 1)) {
        b.longKernel = true;
    }
    b.kind = Boot::Kernel;
    b.linuxImage = r;
    b.detail = b.longKernel ? "Linux · x86-64" : "Linux · x86";
    return true;
}

// Match the installer layout and the kernel's version string. Do not
// interpret command lines or arbitrary text from any boot loader config.
bool debianSetup(Image& img, const Record& file, const std::vector<Record>& entries) {
    if (file.name != "linux" && file.name != "vmlinuz")
        return false;
    if (std::none_of(entries.begin(), entries.end(),
                     [](const Record& r) { return !r.directory && r.name == "initrd.gz"; }))
        return false;
    auto header = img.read(file.data.start, 1024);
    const u32 offset = 0x200u + le16(header.data() + 0x20e);
    if (offset < 0x220 || offset >= file.data.bytes)
        return false;
    auto value = img.read(file.data.start + offset, std::min(256u, file.data.bytes - offset));
    std::string version(value.begin(), std::find(value.begin(), value.end(), 0));
    return version.find("Debian ") != std::string::npos;
}

bool findLinux(Image& img, Region root, Boot& b) {
    std::vector<Region> dirs{root};
    auto entries = list(img, root);
    for (const auto& f : entries)
        if (f.directory && (f.name == "boot" || f.name == "isolinux" || f.name == "casper" ||
                            f.name == "live" || f.name == "install.386" || f.name == "install.amd"))
            dirs.push_back(f.data);
    for (Region dir : dirs) {
        auto files = list(img, dir);
        for (auto& e : files) {
            if (e.directory || !(e.name.find("vmlinuz") == 0 || e.name == "bzimage" ||
                                 e.name == "linux" || e.name == "kernel"))
                continue;
            if (!kernelImage(img, e.data, b))
                continue;
            b.debianInstaller = b.kind == Boot::Kernel && !b.alpine && debianSetup(img, e, files);
            const auto suffix = e.name.substr(e.name.find_first_of("-_.") == std::string::npos
                                                      ? e.name.size()
                                                      : e.name.find_first_of("-_."));
            for (const auto& f : files) {
                if (f.directory)
                    continue;
                if (f.name == "initramfs" + suffix || f.name == "initrd" + suffix ||
                    (b.debianInstaller && f.name == "initrd.gz")) {
                    b.initrd = f.data;
                    break;
                }
                if (!b.initrd.bytes && (f.name.find("initrd") == 0 || f.name.find("initramfs") == 0 ||
                                        f.name == "core.gz" || f.name == "rootfs.gz"))
                    b.initrd = f.data;
            }
            return true;
        }
    }
    return false;
}

bool optical(Image& img, Boot& b) {
    if (img.size() < 18 * 2048)
        return false;
    Region root;
    u64 catalog = 0;
    for (u32 sector = 16; sector <= 63 && u64(sector + 1) * 2048 <= img.size(); sector++) {
        auto h = img.read(sector * 2048, 2048);
        if (!same(&h[1], "CD001"))
            break;
        if (h[0] == 1 && le16(&h[128]) == 2048 && h[156] >= 34) {
            root = extent(h.data() + 156);
            // Select a known boot preset only from the volume identifier.
            // No command line is ever evaluated from a media label.
            b.alpine = same(&h[40], "alpine-virt ") || same(&h[40], "alpine-standard ");
        }
        if (h[0] == 0 && same(&h[7], "EL TORITO SPECIFICATION"))
            catalog = u64(le32(&h[71])) * 2048;
        if (h[0] == 255)
            break;
    }
    if (!root.bytes && !catalog)
        return false;
    if (!img.qcow())
        b.format = "ISO";
    if (root.bytes && findLinux(img, root, b)) {
        if (b.kind == Boot::Kernel && !b.alpine && !b.debianInstaller && b.initrd.bytes) {
            const auto files = list(img, root);
            auto contains = [&](const char* name) {
                return std::any_of(files.begin(), files.end(), [&](const Record& f) {
                    return !f.directory && f.data.bytes && f.name == name;
                });
            };
            b.androidX86 = contains("kernel") && contains("initrd.img") && contains("ramdisk.img") &&
                           (contains("system.sfs") || contains("system.img"));
        }
        return true;
    }
    if (!catalog) {
        b.detail = "没有找到 BIOS 引导目录";
        return true;
    }
    Bytes c = img.read(catalog, 64);
    u16 sum = 0;
    for (unsigned i = 0; i < 32; i += 2)
        sum += le16(c.data() + i);
    if (sum || c[0] != 1 || c[30] != 0x55 || c[31] != 0xaa)
        throw Error("光盘启动目录校验失败");
    if (c[1] != 0 || c[32] != 0x88 || c[33] > 4) {
        b.kind = Boot::Unsupported;
        b.detail = "需要 PC BIOS 启动项";
        return true;
    }
    b.segment = le16(&c[34]);
    if (!b.segment)
        b.segment = 0x7c0;
    b.count = le16(&c[38]);
    if (!b.count)
        b.count = 4;
    b.sector = u64(le32(&c[40])) * 2048;
    b.emulation = c[33];
    b.kind = Boot::Optical;
    if (b.emulation) {
        static const unsigned counts[] = {0, 2400, 2880, 5760, 0};
        if (b.sector > img.size())
            throw Error("无效的 El Torito 目录");
        b.sectors = b.emulation == 4 ? (img.size() - b.sector) / 512 : counts[b.emulation];
        checkRange(img.size(), b.sector, b.sectors * 512);
        b.count = 1;
    }
    checkRange(img.size(), b.sector, u64(b.count) * 512);
    if (u32(b.segment) * 16 + u32(b.count) * 512 > 0xa0000 || b.segment < 0x50)
        throw Error("光盘启动地址无效");
    b.detail = "El Torito · BIOS";
    return true;
}
} // namespace

Boot inspect(Image& img) {
    Boot b;
    b.bytes = img.size();
    b.format = img.qcow() ? "QCOW2" : "IMG";
    auto h = img.read(0, 512);
    if (same(h.data(), "ANDROID!") || same(h.data(), "VNDRBOOT") || le32(h.data()) == 0xed26ff3a) {
        b.kind = Boot::Unsupported;
        b.detail = "这是安卓分区，请选择完整的 PC 启动镜像";
        return b;
    }
    if (same(h.data(), "PK\x03\x04")) {
        b.kind = Boot::Unsupported;
        b.detail = "压缩包或手机固件无法直接启动";
        return b;
    }
    if (img.size() <= 64 * 1024 * 1024 && kernelImage(img, {0, u32(img.size())}, b)) {
        b.format = "bzImage";
        return b;
    }
    if (optical(img, b))
        return b;
    if (img.size() >= 2 * 1024 * 1024 && !(img.size() % 512)) {
        Disk source(img);
        if (findDiskLinux(source, b))
            return b;
    }
    if (le16(&h[510]) != 0xaa55) {
        b.detail = "没有找到可用的 PC 启动扇区";
        return b;
    }
    if (img.size() % 512)
        throw Error("磁盘长度不是 512 字节的整倍数");
    const auto count = img.size() / 512;
    b.sectors = count;
    b.kind = (count == 720 || count == 1440 || count == 2400 || count == 2880 || count == 5760 ||
              count == 640 || count == 320 || count == 360)
                     ? Boot::Floppy
                     : Boot::Hard;
    b.detail = (b.kind == Boot::Floppy ? "软盘" : "硬盘") + std::string(" · BIOS");
    return b;
}

std::string Boot::defaultArgs(bool writable) const {
    if (diskLinux()) {
        std::string args = "root=/dev/vda";
        if (rootPartition > 0)
            args += std::to_string(rootPartition);
        return args + (writable ? " rw rootwait" : " ro rootwait");
    }
    if (debianInstaller)
        return "DEBIAN_FRONTEND=text TERM=vt102 fb=false";
    if (androidX86)
        return "root=/dev/ram0 SRC= DATA= nomodeset DEBUG=1";
    return alpine && kind == Kernel ? "modules=loop,squashfs,virtio_blk,isofs usbdelay=1" : "";
}

std::string Boot::description() const {
    return std::to_string(int(kind)) + "\n" + format + "\n" + detail + "\n" + std::to_string(bytes) +
           "\n" +
           (longKernel       ? "64"
            : kind == Kernel ? "32"
                             : "16") +
           "\n" +
           (diskLinux()                ? "root:" + std::to_string(rootPartition)
            : androidX86               ? "android-x86"
            : debianInstaller          ? "debian-installer"
            : alpine && kind == Kernel ? "alpine"
                                       : "generic");
}
} // namespace layer

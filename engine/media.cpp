#include "media.h"
#include "partition.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <limits>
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

// Disk handles use positioned I/O exclusively. Checkpoint handles still use
// their sequential FILE stream, including fflush before fsync.
template <class Operation>
bool transfer(u64 at, size_t n, Operation io) {
    constexpr u64 limit = std::numeric_limits<off_t>::max();
    if (at > limit || n > limit - at)
        return false;
    for (size_t done = 0; done < n;) {
        size_t count = std::min<size_t>(n - done, std::numeric_limits<ssize_t>::max());
        ssize_t step = io(done, count, off_t(at + done));
        if (step < 0 && errno == EINTR)
            continue;
        if (step <= 0)
            return false;
        done += size_t(step);
    }
    return true;
}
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
#ifdef _WIN32
    bool ok = !layer_seek(f.get(), i64(at), SEEK_SET) && std::fread(dst, 1, n, f.get()) == n;
#else
    int fd = fileno(f.get());
    bool ok = transfer(at, n, [&](size_t done, size_t count, off_t offset) {
        return pread(fd, static_cast<u8*>(dst) + done, count, offset);
    });
#endif
    if (!ok)
        throw Error("磁盘读取失败");
}

void File::write(u64 at, const void* src, size_t n) {
    constexpr auto failure = "写入失败，请检查可用空间";
    if (at > size || n > UINT64_MAX - at)
        throw Error(failure);
#ifdef _WIN32
    bool ok = !layer_seek(f.get(), i64(at), SEEK_SET) && std::fwrite(src, 1, n, f.get()) == n;
#else
    int fd = fileno(f.get());
    bool ok = transfer(at, n, [&](size_t done, size_t count, off_t offset) {
        return pwrite(fd, static_cast<const u8*>(src) + done, count, offset);
    });
#endif
    if (!ok)
        throw Error(failure);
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
    // Only cache bytes from the immutable image, never a delta or target.
    // Table entries are aligned to eight bytes and cannot straddle a page.
    constexpr u64 page = 4096;
    checkRange(file.size, at, 8);
    const u64 start = at & ~(page - 1);
    auto& slot = tables[data ? 1 + (start / page) % (tables.size() - 1) : 0];
    if (slot.tag != start) {
        slot.tag = UINT64_MAX; // A short read must not publish a partial page.
        slot.bytes.resize(page);
        file.read(start, slot.bytes.data(), size_t(std::min(page, file.size - start)));
        slot.tag = start;
    }
    // Validate each descriptor in its original L1 or L2 context, even on hits.
    u64 d = be64(slot.bytes.data() + (at - start));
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
    // 64 normal 64 KiB clusters cost 4 MiB. Even a 2 MiB cluster size
    // cannot exceed the previous worst-case resident payload of 8 MiB.
    if (recent.empty())
        recent.resize(std::min(64u, (8u << 20) >> bits));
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

Disk::Disk(PrivateBlank blank) : raw(&blank.file) {
    // The first sectors belong solely to the guest. Never parse their contents
    // as a host file header, even if they happen to look like QCOW2.
    if (raw->size < 512 || raw->size % 512 || raw->size > (64ULL << 30))
        throw Error("虚拟硬盘容量无效");
}

// Each record stores one page and its base index. An interrupted index write is
// detected, not treated as a different page. Original images are always immutable.
Disk::Disk(Image& img, const std::string& path) : base(&img) {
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

Disk::Disk(Disk& container,u64 offset,u64 bytes,bool writable)
    : parent(&container),origin(offset),length(bytes),writeWindow(writable) {
    if (container.parent || bytes<512 || offset>container.size()
        || bytes>container.size()-offset || (writable && !container.writable()))
        throw Error("镜像分区范围或写入模式无效");
}

void Disk::read(u64 at, void* dst, size_t n) {
    checkRange(size(), at, n);
    if (parent) return parent->read(origin+at,dst,n);
    if (raw) {
        raw->read(at, dst, n);
        return;
    }
    u8* out = static_cast<u8*>(dst);
    if (map.empty()) {
        base->read(at, dst, n);
        return;
    }
    while (n) {
        u32 within = at % Page;
        size_t chunk = std::min<size_t>(n, Page - within);
        auto it = map.find(u32(at / Page));
        if (it != map.end())
            delta->read(it->second + within, out, chunk);
        else
            base->read(at, out, chunk);
        out += chunk;
        at += chunk;
        n -= chunk;
    }
}

void Disk::write(u64 at, const void* src, size_t n) {
    checkRange(size(), at, n);
    if (parent) {
        if (!writeWindow) throw Error("此分区为只读");
        return parent->write(origin+at,src,n);
    }
    if (raw) {
        raw->write(at, src, n);
#ifdef _WIN32
        // POSIX pwrite has already handed the bytes to the kernel.
        raw->flush();
#endif
        return;
    }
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
            base->read(start, bytes + 8, std::min<u64>(Page, size() - start));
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
#ifdef _WIN32
    flush();
#endif
}

void Disk::flush() {
    if (parent) return parent->flush();
    if (raw)
        raw->flush();
    if (delta)
        delta->flush();
}

void Disk::sync() {
    if (parent) return parent->sync();
    if (raw)
        raw->sync();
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
    if (r.bytes < 512 || r.bytes > 128 * 1024 * 1024)
        return false;
    auto h = img.read(r.start, std::min(r.bytes, 1024u));
    if (b.armHeader(h.data(), r.bytes)) {
        b.kind = Boot::Kernel;
        b.linuxImage = r;
        b.detail = "Linux · ARM64";
        return true;
    }
    if (r.bytes < 4096 || r.bytes > 64 * 1024 * 1024)
        return false;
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

// AOSP boot v4 may separate its generic ramdisk into init_boot.img.
// Never guess a ramdisk from filenames outside this exact two-part layout.
bool bootImage(Image& img, Region file, Boot& b, const Record* init = nullptr) {
    auto parse = [&](Region r, Boot& boot, AndroidPart part) {
        return androidBootLayout(img.read(r.start, std::min(r.bytes, 2048u)), r.bytes, boot, part);
    };
    b.kind = Boot::Unsupported;
    b.detail = parse(file, b, init ? AndroidPart::Kernel : AndroidPart::Complete);
    if (!b.detail.empty())
        return false;
    b.linuxImage.start += file.start;
    if (init) {
        Boot rd;
        b.detail = parse(init->data, rd, AndroidPart::Init);
        if (!b.detail.empty())
            return false;
        b.initrd = {init->data.start + rd.initrd.start, rd.initrd.bytes};
        b.id += "-split";
        b.title = "/boot.img + /init_boot.img";
    } else
        b.initrd.start += file.start;
    if (!kernelImage(img, b.linuxImage, b)) {
        b.detail = "Android boot.img 内核不兼容，需要 bzImage 或 ARM64 Image / Image.gz";
        return false;
    }
    if (b.kind != Boot::Kernel)
        return false;
    b.androidBoot = true;
    b.detail = "Android Boot · " + b.detail + "（仅内核与 ramdisk）";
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

// Only visit known installer directories. Ignore the bootloader's scripts and
// labels. The mode comes from xloadflags in the actual kernel header.
bool bootDirectory(const std::string& name) {
    return name == "boot" || name == "isolinux" || name == "casper" || name == "live" ||
           name == "install.386" || name == "install.amd" || name == "install.amd64" || name == "i386" ||
           name == "i686" || name == "x86" || name == "x86_64" || name == "amd64" || name == "arch" ||
           name == "linux32" || name == "linux64" || name == "arm64" || name == "aarch64" ||
           name == "install.arm64";
}

Region initrdFor(const Record& kernel, const std::vector<Record>& files, bool debian) {
    auto sep = kernel.name.find_first_of("-_.");
    auto suffix = sep == std::string::npos ? std::string{} : kernel.name.substr(sep);
    Region fallback;
    unsigned possible = 0;
    for (const auto& f : files) {
        if (f.directory || !f.data.bytes)
            continue;
        if (f.name == "initramfs" + suffix || f.name == "initrd" + suffix ||
            f.name == "initrd.img" + suffix ||
            (!suffix.empty() &&
             (f.name == "initramfs" + suffix + ".img" || f.name == "initrd" + suffix + ".gz")) ||
            (debian && f.name == "initrd.gz"))
            return f.data;
        // A named kernel must not silently borrow a lone initrd from another
        // release. A single generic initrd is common on installer media.
        if (f.name == "initrd" || f.name == "initrd.img" || f.name == "initrd.gz" ||
            f.name == "initramfs" || f.name == "initramfs.img" || f.name == "initramfs.gz" ||
            f.name == "initrd.lz" || f.name == "initrd.xz" || f.name == "initrd.zst" ||
            f.name == "core.gz" || f.name == "rootfs.gz") {
            fallback = f.data;
            ++possible;
        }
    }
    return possible == 1 ? fallback : Region{};
}

const Record* findEntry(const std::vector<Record>& entries, const char* name, bool dir = false) {
    for (auto& f : entries)
        if (f.name == name && f.directory == dir && f.data.bytes)
            return &f;
    return nullptr;
}

bool armInstaller(Image& img, const std::vector<Record>& entries) {
    auto disk = findEntry(entries, "_disk", true);
    if (!disk || !findEntry(entries, "initrd.gz"))
        return false;
    auto meta = list(img, disk->data);
    auto info = findEntry(meta, "info");
    if (!info || info->data.bytes > 512)
        return false;
    auto data = img.read(info->data.start, info->data.bytes);
    std::string text(data.begin(), data.end());
    return text.starts_with("Debian GNU/Linux ") && text.find("arm64 - netboot") != std::string::npos;
}

// Inspect the Live files instead of trusting a volume label or executing a
// bootloader configuration. The package manifest is evidence of GNOME, not
// proof that the guest has reached the desktop.
void liveProfile(Image& img, const std::vector<Record>& files, Boot& b) {
    if (!b.initrd.bytes)
        return;
    for (auto& f : files) {
        if (f.directory || !f.name.ends_with(".squashfs") || f.data.bytes < 96)
            continue;
        if (le32(img.read(f.data.start, 4).data()) == 0x73717368) {
            b.casper = true;
            break;
        }
    }
    if (!b.casper)
        return;
    auto manifest = findEntry(files, "filesystem.manifest");
    if (!manifest || !manifest->data.bytes || manifest->data.bytes > 512 * 1024)
        return;
    auto bytes = img.read(manifest->data.start, manifest->data.bytes);
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    bool desktop = false, gnome = false;
    while (!text.empty()) {
        auto line = text.substr(0, text.find('\n'));
        auto name = line.substr(0, line.find_first_of(" \t"));
        desktop |= name == "ubuntu-desktop" || name == "ubuntu-desktop-minimal";
        gnome |= name == "gnome-shell";
        text.remove_prefix(line.size() + (line.size() < text.size()));
    }
    b.ubuntuDesktop = desktop && gnome;
    if (b.ubuntuDesktop)
        b.detail = std::string("Ubuntu Desktop · ") + (b.arm64        ? "ARM64"
                                                       : b.longKernel ? "x86-64"
                                                                      : "x86");
}

void findLinux(Image& img, Region root, const std::vector<Record>& entries, const Boot& b,
               BootMenu& menu) {
    struct Folder {
        Region data;
        unsigned level;
        std::string path;
    };

    std::vector<Folder> dirs{{root, 0, "/"}};
    unsigned budget = 128;
    for (size_t i = 0; i < dirs.size() && budget; ++i) {
        const auto level = dirs[i].level;
        const auto path = dirs[i].path;
        std::vector<Record> subdir;
        if (i)
            subdir = list(img, dirs[i].data);
        const auto& files = i ? subdir : entries;
        for (const auto& e : files) {
            if (e.directory) {
                if (level < 3 && dirs.size() < 32 && bootDirectory(e.name) &&
                    std::none_of(
                            dirs.begin(), dirs.end(),
                            [&](const Folder& d) { return d.data.start == e.data.start; }))
                    dirs.push_back({e.data, level + 1, path + e.name + "/"});
                continue;
            }
            if (!(e.name.starts_with("vmlinuz") || e.name == "bzimage" || e.name == "linux" ||
                  e.name == "kernel" || e.name == "image" || e.name == "image.gz" ||
                  e.name.starts_with("image-")))
                continue;
            if (!budget)
                break;
            --budget;
            Boot candidate = b;
            if (!kernelImage(img, e.data, candidate))
                continue;
            if (candidate.kind != Boot::Kernel) {
                menu.rejected = std::move(candidate);
                continue;
            }
            candidate.title = path + e.name;
            candidate.debianInstaller =
                    !b.alpine && (candidate.arm64 ? (!i && e.name == "linux" && armInstaller(img, files))
                                                  : debianSetup(img, e, files));
            candidate.initrd = initrdFor(e, files, candidate.debianInstaller);
            if (path == "/casper/")
                liveProfile(img, files, candidate);
            candidate.androidX86 = !candidate.arm64 && !i && e.name == "kernel" &&
                                   candidate.initrd.bytes && findEntry(files, "initrd.img") &&
                                   findEntry(files, "ramdisk.img") &&
                                   (findEntry(files, "system.sfs") || findEntry(files, "system.img"));
            candidate.id =
                    "iso-" + std::to_string(e.data.start) + "-" + std::to_string(candidate.initrd.start);
            if (std::none_of(menu.entries.begin(), menu.entries.end(),
                             [&](const Boot& known) { return known.id == candidate.id; }))
                menu.entries.push_back(std::move(candidate));
            if (menu.entries.size() == BootMenu::maxKernels)
                break;
        }
        if (menu.entries.size() == BootMenu::maxKernels)
            break;
    }
    // Explicit virtual-device layouts only, never a phone firmware bundle.
    // Keep the original ISO as /dev/vda for the Android-x86 guest.
    if (menu.entries.empty()) {
        const auto* file = findEntry(entries, "boot.img");
        const auto* init = findEntry(entries, "init_boot.img");
        const auto* squash = findEntry(entries, "system.sfs");
        const auto* ext = findEntry(entries, "system.img");
        const bool pair = init && entries.size() == 2;
        const bool android = file && entries.size() == (init ? 4u : 3u) &&
                             findEntry(entries, "ramdisk.img") &&
                             ((squash && squash->data.bytes >= 96 &&
                               le32(img.read(squash->data.start, 4).data()) == 0x73717368) ||
                              (ext && ext->data.bytes >= 2048 &&
                               le16(img.read(ext->data.start + 1080, 2).data()) == 0xef53));
        Boot candidate = b;
        if (file && (pair || android) && bootImage(img, file->data, candidate, init) &&
            (!android || !candidate.arm64)) {
            if (android) {
                candidate.id = "iso-android-" + std::to_string(file->data.start);
                if (!init)
                    candidate.title = "/boot.img";
                candidate.detail = candidate.longKernel ? "Android-x86 · x86-64" : "Android-x86 · x86";
                candidate.androidX86 = true;
            }
            menu.entries.push_back(std::move(candidate));
        }
    }
    // Keep the historical architecture preference. Within an architecture
    // prefer an identified kernel/initrd pair, then preserve directory order.
    auto rank = [](const Boot& boot) {
        return (boot.arm64 ? 2 : boot.longKernel ? 0 : 4) + (boot.initrd.bytes ? 0 : 1);
    };
    std::stable_sort(menu.entries.begin(), menu.entries.end(),
                     [&](const Boot& x, const Boot& y) { return rank(x) < rank(y); });
}

// Inspect actual PE headers. A filename alone is not evidence of a CPU type.
unsigned peMachine(Image& img, const Region& r) {
    if (r.bytes < 70)
        return 0;
    auto dos = img.read(r.start, 64);
    if (!same(dos.data(), "MZ"))
        return 0;
    u32 off = le32(dos.data() + 0x3c);
    if (off < 64 || off > r.bytes - 6)
        return 0;
    auto pe = img.read(r.start + off, 6);
    return le32(pe.data()) == 0x4550 ? le16(pe.data() + 4) : 0;
}

const char* peName(unsigned machine) {
    switch (machine) {
        case 0xaa64:
            return "ARM64";
        case 0x8664:
            return "x86-64";
        case 0x14c:
            return "x86";
        default:
            return "";
    }
}

// A UKI may carry a Linux boot-protocol image and an initrd inside a PE.
// This is *not* a UEFI implementation: never execute its stub, commands or
// add-ons. Leave signed, multi-profile and board-specific images to firmware.
// https://uapi-group.org/specifications/specs/unified_kernel_image/
void efiKernel(Image& img, u32 offset, unsigned machine, Boot& b) {
    if ((machine != 0x8664 && machine != 0xaa64) || img.size() > 512u << 20 ||
        u64(offset) + 264 > img.size())
        return;
    auto pe = img.read(offset, 264);
    const auto* opt = pe.data() + 24;
    if (le16(pe.data() + 20) != 240 || le16(opt) != 0x20b || le16(opt + 68) != 10)
        return;
    b.detail = std::string("UEFI 应用 · ") + peName(machine) + "，需要 UEFI 固件服务";
    const u32 count = le16(pe.data() + 6), headers = le32(opt + 60);
    const u32 dirs = le32(opt + 108);
    if (count == 0 || count > 96 || headers > img.size() || u64(offset) + 264 + count * 40 > headers ||
        dirs < 5 || dirs > 16 || le64(opt + 112 + 4 * 8))
        return;
    auto table = img.read(u64(offset) + 264, count * 40);
    std::vector<Region> used;
    Region kernel, rd;
    for (u32 i = 0; i < count; i++) {
        auto* row = table.data() + i * 40;
        std::string name(reinterpret_cast<const char*>(row), 8);
        while (!name.empty() && !name.back())
            name.pop_back();
        if (name == ".profile" || name == ".pcrsig" || name == ".pcrpkey" || name == ".dtb" ||
            name == ".dtbauto" || name == ".ucode" || name == ".efifw" || name == ".hwids")
            return;
        const u32 length = le32(row + 8), raw = le32(row + 16), pos = le32(row + 20);
        if (raw) {
            if (pos < headers || u64(pos) + raw > img.size() ||
                std::any_of(used.begin(), used.end(), [&](Region r) {
                    return pos < r.start + r.bytes && r.start < u64(pos) + raw;
                }))
                return;
            used.emplace_back(pos, raw);
        }
        if (name != ".linux" && name != ".initrd")
            continue;
        Region& part = name == ".linux" ? kernel : rd;
        if (part.bytes || !length || length > raw || length > 256u << 20)
            return;
        part = {pos, length};
    }
    if (!kernel.bytes)
        return;
    Boot candidate = b;
    if (!kernelImage(img, kernel, candidate) || candidate.kind != Boot::Kernel ||
        !candidate.longKernel || candidate.arm64 != (machine == 0xaa64)) {
        b.detail = "Linux UKI 的内核格式或架构不匹配";
        return;
    }
    candidate.initrd = rd;
    candidate.format = "UKI";
    candidate.id = "uki";
    candidate.title = rd.bytes ? ".linux + .initrd" : ".linux";
    candidate.detail += " · UKI 内核直启（不执行 EFI 引导程序）";
    b = std::move(candidate);
}

std::string efiArchitecture(Image& img, const std::vector<Record>& entries) {
    auto efi = findEntry(entries, "efi", true);
    if (!efi)
        return {};
    const auto contents = list(img, efi->data);
    auto boot = findEntry(contents, "boot", true);
    if (!boot)
        return {};
    auto files = list(img, boot->data);
    std::string arch;
    for (auto name : {"bootx64.efi", "bootia32.efi", "bootaa64.efi"}) {
        if (auto file = findEntry(files, name)) {
            auto label = peName(peMachine(img, file->data));
            if (*label) {
                if (!arch.empty())
                    arch += " / ";
                arch += label;
            }
        }
    }
    return arch;
}

bool windowsMedia(Image& img, const std::vector<Record>& entries) {
    if (!findEntry(entries, "bootmgr") && !findEntry(entries, "bootmgr.efi"))
        return false;
    auto sources = findEntry(entries, "sources", true);
    if (!sources)
        return false;
    auto files = list(img, sources->data);
    auto wim = findEntry(files, "boot.wim");
    if (!wim || wim->data.bytes < 8)
        return false;
    auto sig = img.read(wim->data.start, 8);
    return std::memcmp(sig.data(), "MSWIM\0\0\0", 8) == 0;
}

bool optical(Image& img, Boot& b, BootMenu& menu) {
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
    auto entries = list(img, root);
    if (root.bytes)
        findLinux(img, root, entries, b, menu);
    auto arch = menu.entries.empty() ? efiArchitecture(img, entries) : std::string{};
    if (menu.entries.empty() && windowsMedia(img, entries)) {
        b.kind = Boot::Unsupported;
        b.detail = "Windows 安装盘" + (arch.empty() ? "" : " · " + arch) + "，暂不支持启动";
        return true;
    }
    auto noBios = [&]() {
        b.kind = Boot::Unsupported;
        b.detail = arch.empty() ? "未找到可用的 PC BIOS 启动项" : "UEFI · " + arch + "，暂不支持启动";
        return true;
    };
    if (!catalog)
        return noBios();
    try {
        // A corrupt or EFI-only fallback must not hide direct Linux kernels.
        if (catalog > img.size() - 64)
            throw Error("光盘启动目录不完整");
        Bytes c = img.read(catalog, size_t(std::min<u64>(2048, img.size() - catalog)));
        u16 sum = 0;
        for (unsigned i = 0; i < 32; i += 2)
            sum += le16(c.data() + i);
        if (sum || c[0] != 1 || c[30] != 0x55 || c[31] != 0xaa)
            throw Error("光盘启动目录校验失败");
        auto add = [&](unsigned at) {
            const u8* e = c.data() + at;
            if (e[0] != 0x88 || e[1] > 4)
                return;
            Boot cd = b;
            cd.segment = le16(e + 2);
            if (!cd.segment)
                cd.segment = 0x7c0;
            cd.count = le16(e + 6);
            if (!cd.count)
                cd.count = 4;
            cd.sector = u64(le32(e + 8)) * 2048;
            cd.emulation = e[1];
            cd.kind = Boot::Optical;
            if (!cd.sector || cd.sector >= img.size())
                throw Error("无效的 El Torito 目录");
            if (cd.emulation) {
                static const unsigned counts[] = {0, 2400, 2880, 5760, 0};
                cd.sectors = cd.emulation == 4 ? (img.size() - cd.sector) / 512 : counts[cd.emulation];
                checkRange(img.size(), cd.sector, cd.sectors * 512);
                cd.count = 1;
            }
            checkRange(img.size(), cd.sector, u64(cd.count) * 512);
            if (u32(cd.segment) * 16 + u32(cd.count) * 512 > 0xa0000 || cd.segment < 0x50)
                throw Error("光盘启动地址无效");
            cd.id = "cd-" + std::to_string(at / 32);
            cd.title = "El Torito #" + std::to_string(cd.sector / 2048);
            cd.detail = "El Torito · BIOS";
            menu.entries.push_back(std::move(cd));
        };
        if (c[1] == 0)
            add(32);
        for (unsigned at = 64; at + 32 <= c.size() && (c[at] == 0x90 || c[at] == 0x91);) {
            bool last = c[at] == 0x91, bios = c[at + 1] == 0;
            unsigned count = le16(c.data() + at + 2);
            at += 32;
            if (!count || count > (c.size() - at) / 32)
                break;
            for (unsigned j = 0; j < count; ++j, at += 32)
                if (bios && menu.entries.size() < 32)
                    add(at);
            if (last)
                break;
        }
    } catch (const Error&) {
        if (menu.entries.empty())
            throw;
    }
    return noBios();
}

Boot detect(Image& img, BootMenu& menu) {
    Boot b;
    b.bytes = img.size();
    b.format = img.qcow() ? "QCOW2" : "IMG";
    auto h = img.read(0, 512);
    if (same(h.data(), "ANDROID!")) {
        b.format = "boot.img";
        if (img.size() > UINT32_MAX) {
            b.kind = Boot::Unsupported;
            b.detail = "Android boot.img 超过大小限制";
        } else
            bootImage(img, {0, u32(img.size())}, b);
        return b;
    }
    if (auto issue = packageIssue(img); !issue.empty()) {
        b.kind = Boot::Unsupported;
        b.detail = issue;
        if (!img.qcow()) {
            auto magic = img.read(0, 4);
            if (!std::memcmp(magic.data(), "PK\3\4", 4))
                b.format = "ZIP";
            else if (issue.starts_with("Windows"))
                b.format = "ISO";
        }
        return b;
    }
    if (!img.qcow() && huaweiUpdateApp(img, b)) {
        if (!kernelImage(img, b.linuxImage, b) || b.kind != Boot::Kernel)
            throw Error("华为 UPDATE.APP 内核格式不支持（需要 ARM64 Linux Image 或 Image.gz）");
        b.format = "UPDATE.APP";
        b.id = b.arm64 ? "huawei-update-arm64" : "huawei-update-x64";
        b.title = "Huawei UPDATE.APP / KERNEL";
        b.detail = b.arm64 ? "HarmonyOS UPDATE.APP · ARM64" : "Huawei UPDATE.APP · x86-64";
        return b;
    }
    if (!img.qcow() && same(h.data()+257,"ustar") && openHarmonyTar(img,b)) {
        if (!kernelImage(img,b.linuxImage,b) || b.kind!=Boot::Kernel)
            throw Error("HarmonyOS 归档缺少可用的 Linux 内核");
        b.format="TAR";
        if (b.arm64) {
            b.id="ohos-arm64";
            b.title="HarmonyOS ARM64 / Image";
            b.detail="HarmonyOS · ARM64";
        } else {
            if (!b.longKernel)
                throw Error("OpenHarmony 缺少 x86-64 Linux 内核");
            b.id="ohos-x64";
            b.title="OpenHarmony /images/bzImage";
            b.detail="OpenHarmony · x86-64";
        }
        return b;
    }
    if (img.size() <= 128 * 1024 * 1024 && kernelImage(img, {0, u32(img.size())}, b)) {
        b.format = b.arm64 ? "Image" : "bzImage";
        b.id = "kernel";
        b.title = b.format;
        return b;
    }
    if (le32(h.data() + 0x38) == 0x644d5241) {
        b.kind = Boot::Unsupported;
        b.format = "Image";
        b.detail = "ARM64 内核大小无效";
        return b;
    }
    if (optical(img, b, menu))
        return b;
    if (img.size() >= 2 * 1024 * 1024 && !(img.size() % 512)) {
        Disk source(img);
        scanDiskLinux(source, menu);
        for (auto& kernel : menu.entries) {
            kernel.format = b.format;
            kernel.bytes = b.bytes;
        }
    }
    if (same(h.data(), "MZ")) {
        auto machine = peMachine(img, {0, u32(std::min<u64>(img.size(), UINT32_MAX))});
        if (*peName(machine)) {
            b.kind = Boot::Unsupported;
            b.format = "PE";
            b.detail = std::string("PE · ") + peName(machine) + "，请选择启动镜像";
            efiKernel(img, le32(h.data() + 0x3c), machine, b);
            return b;
        }
    }
    if (le16(&h[510]) != 0xaa55 ||
        std::none_of(h.begin(), h.begin() + 440, [](u8 v) { return v != 0; })) {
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
    b.id = b.kind == Boot::Floppy ? "floppy" : "mbr";
    b.title = b.kind == Boot::Floppy ? "Floppy" : "MBR";
    return b;
}

} // namespace

bool Boot::armHeader(const u8* h, u32 length) {
    // Both callers provide min(length, 1024) bytes of a bounded region.
    if (length >= 512 && le16(h) == 0x8b1f && gzipArmPrefix(h, std::min(length, 1024u))) {
        arm64 = longKernel = compressedArm = true;
        return true;
    }
    if (length < 4096)
        return false;
    const bool wrapped = le16(h) == 0x5a4d && le32(h + 4) == 0x676d697a && le32(h + 24) == 0x70697a67 &&
                         h[28] == 0 && le32(h + 0x3c) == 64 && le32(h + 64) == 0x4550 &&
                         le16(h + 68) == 0xaa64 && le32(h + 8) >= 64 && le32(h + 8) < length &&
                         le32(h + 12) >= 19 && le32(h + 12) <= length - le32(h + 8);
    if (!wrapped && le32(h + 56) != 0x644d5241)
        return false;
    arm64 = longKernel = true;
    compressedArm = wrapped;
    return true;
}

BootMenu scan(Image& img) {
    BootMenu menu;
    auto other = detect(img, menu);
    if (other.bootable())
        menu.entries.push_back(std::move(other));
    else if (menu.rejected.detail.empty())
        menu.rejected = std::move(other);
    return menu;
}

Boot BootMenu::select(unsigned target, const std::string& id) const {
    if (target != Boot::Auto && target != Boot::I386 && target != Boot::Amd64 &&
        target != Boot::Aarch64 && target != Boot::Any64)
        throw Error("无法识别目标架构");
    const Boot* selected = nullptr;
    unsigned available = 0, debian = 0, android = 0;
    for (auto& e : entries) {
        unsigned arch = e.architecture();
        available |= arch;
        if (e.debianInstaller)
            debian |= arch;
        if (e.androidX86)
            android |= arch;
        if (!selected && (!target || (target & arch)) && (id.empty() || id == e.id))
            selected = &e;
    }
    if (!selected) {
        if (!id.empty())
            throw Error("启动项已变化，请重新选择或切回自动识别");
        if (target)
            throw Error("镜像中没有对应架构的内核");
        return rejected;
    }
    Boot b = *selected;
    b.pinned = !id.empty();
    b.choices = available;
    b.debianTargets = debian;
    b.androidTargets = android;
    return b;
}

Boot inspect(Image& img, unsigned target, const std::string& id) {
    return scan(img).select(target, id);
}

std::string BootMenu::description() const {
    std::string text = select().description() + "\nroots";
    for (int n : roots)
        text += "," + std::to_string(n);
    for (const auto& e : entries) {
        // Machine-readable fields never contain guest paths. The last field
        // is display-only; replace delimiters, controls and non-ASCII bytes.
        std::string name = e.title.substr(0, 140);
        for (auto& ch : name)
            if (ch < 32 || ch > 126 || ch == '|')
                ch = '_';
        std::string type = e.androidX86                         ? "android"
                           : e.androidBoot                      ? "android-boot"
                           : e.format == "UKI"                  ? "uki"
                           : e.huaweiUpdate                     ? "huawei-update"
                           : e.openHarmony                      ? "openharmony"
                           : e.debianInstaller                  ? "debian"
                           : e.ubuntuDesktop && e.diskLinux()   ? "ubuntu-installed"
                           : e.ubuntuDesktop                    ? "ubuntu-desktop"
                           : e.casper                           ? "casper"
                           : e.separateBoot                     ? "split"
                           : e.alpine && e.kind == Boot::Kernel ? "alpine"
                                                                : "generic";
        text += "\n" + e.id + "|" + std::to_string(e.kind) + "|" + std::to_string(e.architecture()) +
                "|" + type + "|" + std::to_string(e.rootPartition) + "|" +
                (e.initrd.bytes ? "1|" : "0|") + name;
    }
    return text;
}

std::string Boot::defaultArgs(bool writable) const {
    if (huaweiUpdate)
        return "root=/dev/ram0 rw init=/init androidboot.hardware=virt ohos.boot.hardware=virt";
    if (openHarmony) {
        std::string args = "sn=Layer init=/bin/init hardware=virt root=/dev/ram0 rw ohos.boot.hardware=virt";
        if (volumes[1].bytes)
            args += " ohos.required_mount.system=/dev/block/vdb@/usr@ext4@ro,barrier=1@wait,required";
        if (volumes[2].bytes)
            args += " ohos.required_mount.vendor=/dev/block/vdc@/vendor@ext4@ro,barrier=1@wait,required";
        if (volumes[3].bytes)
            args += " ohos.required_mount.sys_prod=/dev/block/vdd@/sys_prod@ext4@rw,barrier=1@wait,required";
        if (volumes[4].bytes)
            args += " ohos.required_mount.chip_prod=/dev/block/vde@/chip_prod@ext4@rw,barrier=1@wait,required";
        if (volumes[5].bytes)
            args += " ohos.required_mount.data=/dev/block/vdf@/data@f2fs@nosuid,nodev,noatime,usrquota,"
                    "grpquota,prjquota@wait,required,reservedsize=104857600";
        return args + " rw";
    }
    if (casper)
        return "boot=casper live-media=/dev/vda noprompt";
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
    if (arm64 && alpine && kind == Kernel)
        return "modules=loop,squashfs,virtio_mmio,virtio_blk,virtio_input,isofs usbdelay=1";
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
                                       : "generic") +
           "\n" + std::to_string(architecture()) + "\n" + std::to_string(choices) + "\n" +
           std::to_string(debianTargets) + "\n" + std::to_string(androidTargets);
}
} // namespace layer

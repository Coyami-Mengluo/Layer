#include "partition.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>

namespace layer {
void readRegion(Disk& disk, const Region& data, u64 offset, void* dst, size_t length) {
    if (offset > data.bytes || length > data.bytes - offset)
        throw Error("无效的启动文件范围");
    if (data.pieces.empty()) {
        if (data.start > disk.size() || offset > disk.size() - data.start)
            throw Error("文件起始位置无效");
        disk.read(data.start + offset, dst, length);
        return;
    }
    u8* out = static_cast<u8*>(dst);
    for (const Piece& p : data.pieces) {
        if (!length)
            return;
        if (offset >= p.bytes) {
            offset -= p.bytes;
            continue;
        }
        size_t n = std::min<size_t>(p.bytes - offset, length);
        if (p.start > disk.size() || offset > disk.size() - p.start)
            throw Error("无效的文件区段");
        disk.read(p.start + offset, out, n);
        out += n;
        length -= n;
        offset = 0;
    }
    if (length)
        throw Error("启动文件缺少数据块");
}

namespace {
struct Volume {
    u64 offset, length;
    int number;
};

std::vector<Volume> volumes(Disk& disk) {
    std::vector<Volume> parts;
    auto add = [&](u64 sector, u64 count, int n) {
        if (count < 128 || sector > disk.size() / 512 || count > disk.size() / 512 - sector ||
            parts.size() >= 16)
            return;
        parts.push_back({sector * 512, count * 512, n});
    };
    u8 mbr[512];
    disk.read(0, mbr, sizeof mbr);
    if (le16(mbr + 510) == 0xaa55) {
        bool gpt = false;
        for (int n = 0; n < 4; n++) {
            auto* p = mbr + 446 + 16 * n;
            if (p[4] == 0xee)
                gpt = true;
            if ((p[4] == 0x83 || p[4] == 0x8e) && le32(p + 8))
                add(le32(p + 8), le32(p + 12), n + 1);
        }
        if (gpt && disk.size() >= 1024) {
            u8 h[512];
            disk.read(512, h, 512);
            u32 bytes = le32(h + 12), checksum = le32(h + 16);
            put32(h + 16, 0);
            u32 n = le32(h + 80), size = le32(h + 84);
            u64 at = le64(h + 72);
            if (!std::memcmp(h, "EFI PART", 8) && bytes >= 92 && bytes <= 512 &&
                checksum == crc32(h, bytes) && n && n <= 1024 && size >= 128 && size <= 1024 &&
                std::has_single_bit(size) && at >= 2 && at <= disk.size() / 512 &&
                n * size <= disk.size() - at * 512) {
                Bytes map(size * n);
                disk.read(at * 512, map.data(), map.size());
                if (crc32(map.data(), map.size()) == le32(h + 88)) {
                    for (u32 i = 0; i < n; i++) {
                        auto* p = map.data() + i * size;
                        u64 first = le64(p + 32), last = le64(p + 40);
                        if (!(le64(p) | le64(p + 8)) || first < 2 || last < first ||
                            last >= disk.size() / 512)
                            continue;
                        if (first < le64(h + 40) || last > le64(h + 48))
                            continue;
                        add(first, last - first + 1, int(i + 1));
                    }
                }
            }
        }
    }
    add(0, disk.size() / 512, 0);
    return parts;
}

// Bounded, read-only traversal of /boot. Neither path strings from the guest
// nor symbolic links are resolved on the host. Only regular files are loaded.
struct InvalidFs {};

void check(bool condition) {
    if (!condition)
        throw InvalidFs{};
}

struct Entry {
    std::string name;
    u32 number;
};

// Sort version components as numbers without parsing an untrusted name
// into a fixed-width integer (for example 6.10 should precede 6.9).
bool newer(const Entry& x, const Entry& y) {
    std::string_view a(x.name), b(y.name);
    auto digits = [](std::string_view v) {
        auto n = v.find_first_not_of("0123456789");
        return n == v.npos ? v.size() : n;
    };
    while (!a.empty() && !b.empty()) {
        auto na = digits(a), nb = digits(b);
        if (na && nb) {
            auto p = a.substr(0, na), q = b.substr(0, nb);
            p.remove_prefix(std::min(p.size(), p.find_first_not_of('0')));
            q.remove_prefix(std::min(q.size(), q.find_first_not_of('0')));
            if (p.size() != q.size())
                return p.size() > q.size();
            if (p != q)
                return p > q;
            a.remove_prefix(na);
            b.remove_prefix(nb);
        } else {
            if (a.front() != b.front())
                return a.front() > b.front();
            a.remove_prefix(1);
            b.remove_prefix(1);
        }
    }
    return a.size() != b.size() ? a.size() > b.size() : x.name > y.name;
}

// A kernel at the top of an ext partition may be on a separate /boot.
// Match both ends of the mount using the disk's own metadata. Never pass
// fstab strings, paths, or mount options on to the host or kernel command line.
struct Mount {
    int number;
    std::string label, uuid, boot;

    bool matches(std::string_view spec) const {
        return (!label.empty() && spec == label) || (!uuid.empty() && spec == uuid);
    }
};

struct Node {
    u16 mode = 0;
    u32 size = 0, flags = 0;
    std::array<u8, 60> map{};

    bool directory() const { return (mode & 0xf000) == 0x4000; }

    bool regular() const { return (mode & 0xf000) == 0x8000; }
};

class Ext {
    Disk& disk;
    Volume vol;
    u32 block = 0, groupInodes = 0, descSize = 0, inodeSize = 0, inodes = 0;
    u64 blocks = 0, gdt = 0;
    unsigned metadataReads = 0;
    std::vector<Entry> root;

    Bytes read(u64 offset, u32 bytes) {
        check(offset <= vol.length && bytes <= vol.length - offset && bytes <= 65536 &&
              ++metadataReads <= 8192);
        Bytes data(bytes);
        disk.read(vol.offset + offset, data.data(), bytes);
        return data;
    }

    Bytes readBlock(u64 n) {
        check(n > 0 && n < blocks);
        return read(n * block, block);
    }

    Node inode(u32 number) {
        check(number > 0 && number <= inodes);
        u32 group = (number - 1) / groupInodes, item = (number - 1) % groupInodes;
        auto desc = read(gdt + u64(group) * descSize, descSize);
        u64 table = le32(desc.data() + 8);
        if (descSize >= 64)
            table |= u64(le32(desc.data() + 40)) << 32;
        check(table > 0 && table < blocks);
        auto data = read(table * block + u64(item) * inodeSize, 128);
        Node node;
        node.mode = le16(data.data());
        node.size = le32(data.data() + 4);
        node.flags = le32(data.data() + 32);
        check(!le32(data.data() + 108) && !(node.flags & (0x4 | 0x800 | 0x10000000)));
        std::memcpy(node.map.data(), data.data() + 40, node.map.size());
        return node;
    }

    // A dense boot file may be fragmented but must not contain holes or
    // unwritten extents. Coalesce adjacent blocks to keep the loader cheap.
    void span(Region& file, u64 first, u32 count) {
        check(count && first && first < blocks && count <= blocks - first && file.pieces.size() < 16384);
        u64 start = vol.offset + first * block;
        u32 n = u32(std::min<u64>(u64(block) * count, file.bytes));
        if (!file.pieces.empty() && file.pieces.back().start + file.pieces.back().bytes == start)
            file.pieces.back().bytes += n;
        else
            file.pieces.push_back({start, n});
        file.bytes -= n;
    }

    void indirect(Region& file, u32 n, int depth) {
        if (!depth) {
            span(file, n, 1);
            return;
        }
        auto table = readBlock(n);
        for (u32 i = 0; file.bytes && i < block; i += 4)
            indirect(file, le32(table.data() + i), depth - 1);
    }

    void extents(Region& file, const u8* p, u32 size, int depth, u32 total) {
        check(depth >= 0 && depth <= 5 && size >= 12 && le16(p) == 0xf30a && le16(p + 6) == depth);
        u32 used = le16(p + 2);
        check(used <= le16(p + 4) && le16(p + 4) <= (size - 12) / 12);
        for (u32 i = 0; i < used && file.bytes; i++) {
            auto* e = p + 12 + 12 * i;
            if (depth) {
                u64 next = le32(e + 4) | (u64(le16(e + 8)) << 32);
                auto child = readBlock(next);
                extents(file, child.data(), block, depth - 1, total);
            } else {
                u32 length = le16(e + 4);
                check(length && length <= 32768 && u64(le32(e)) * block == total - file.bytes);
                span(file, le32(e + 8) | (u64(le16(e + 6)) << 32), length);
            }
        }
    }

    Region contents(const Node& node, u32 max) {
        check(node.size > 0 && node.size <= max);
        Region file(0, node.size);
        if (node.flags & 0x80000)
            extents(file, node.map.data(), 60, le16(node.map.data() + 6), node.size);
        else
            for (unsigned i = 0; file.bytes && i < 15; i++)
                indirect(file, le32(node.map.data() + 4 * i), i < 12 ? 0 : int(i) - 11);
        check(!file.bytes && !file.pieces.empty());
        file.bytes = node.size;
        file.start = file.pieces.front().start;
        return file;
    }

    std::vector<Entry> directory(u32 number) {
        Node node = inode(number);
        check(node.directory());
        auto file = contents(node, 2 * 1024 * 1024);
        Bytes data(file.bytes);
        readRegion(disk, file, 0, data.data(), data.size());
        std::vector<Entry> out;
        for (size_t i = 0; i + 8 <= data.size() && out.size() < 4096;) {
            const auto* p = data.data() + i;
            u32 num = le32(p), size = le16(p + 4), length = p[6];
            check(size >= 8 && !(size & 3) && size <= data.size() - i && size <= block - (i % block) &&
                  length <= size - 8);
            if (num && length && p[8] != '.')
                out.push_back({std::string(reinterpret_cast<const char*>(p + 8), length), num});
            i += size;
        }
        return out;
    }

    void search(const std::vector<Entry>& entries, bool top, BootMenu& menu) {
        std::vector<Entry> candidates;
        for (const auto& e : entries) {
            if (e.name == "vmlinuz" || e.name.starts_with("vmlinuz-") || e.name == "bzImage" ||
                e.name == "Image" || e.name == "Image.gz" || e.name.starts_with("Image-"))
                candidates.push_back(e);
        }
        std::sort(candidates.begin(), candidates.end(), newer);
        int tried = 0;
        for (const auto& e : candidates) {
            if (++tried > 24 || menu.entries.size() >= BootMenu::maxKernels)
                break;
            std::string key = "disk-" + std::to_string(vol.number) + "-" + std::to_string(e.number);
            if (std::any_of(menu.entries.begin(), menu.entries.end(),
                            [&](const Boot& b) { return b.id == key; }))
                continue;
            try {
                addKernel(entries, e, key, top, menu);
            } catch (InvalidFs&) {
                // One stale kernel must not hide a valid alternative.
            }
        }
    }

    void addKernel(const std::vector<Entry>& entries, const Entry& e, const std::string& key, bool top,
                   BootMenu& menu) {
        auto node = inode(e.number);
        if (!node.regular() || node.size < 512)
            return;
        Region candidate = contents(node, 128 << 20);
        u8 h[1024]{};
        readRegion(disk, candidate, 0, h, std::min<size_t>(candidate.bytes, sizeof h));
        Boot b;
        if (!b.armHeader(h, candidate.bytes) &&
            (candidate.bytes < 4096 || std::memcmp(h + 0x202, "HdrS", 4) || le16(h + 0x206) < 0x203 ||
             !(h[0x211] & 1)))
            return;
        Region initrd;
        std::string suffix =
                e.name.substr(std::min<size_t>(e.name.starts_with("Image") ? 5 : 7, e.name.size()));
        for (const auto& rd : entries) {
            if (rd.name != "initrd.img" + suffix && rd.name != "initramfs" + suffix &&
                rd.name != "initramfs" + suffix + ".img" && rd.name != "initrd" + suffix &&
                rd.name != "initrd" + suffix + ".img")
                continue;
            auto initNode = inode(rd.number);
            if (initNode.regular()) {
                initrd = contents(initNode, 256 << 20);
                break;
            }
        }
        b.linuxImage = std::move(candidate);
        b.initrd = std::move(initrd);
        b.kind = Boot::Kernel;
        b.rootPartition = vol.number;
        b.id = key;
        b.title = std::string(top ? "/" : "/boot/") + e.name;
        b.longKernel = b.arm64 || (le16(h + 0x206) >= 0x20c && (le16(h + 0x236) & 1));
        b.detail = b.arm64        ? "Linux · ARM64 · 硬盘"
                   : b.longKernel ? "Linux · x86-64 · 硬盘"
                                  : "Linux · x86 · 硬盘";
        menu.entries.push_back(std::move(b));
    }

  public:
    Ext(Disk& source, Volume v) : disk(source), vol(v) {}

    Mount open() {
        auto sb = read(1024, 1024);
        check(le16(sb.data() + 56) == 0xef53);
        u32 shift = le32(sb.data() + 24);
        check(shift <= 6);
        block = 1024u << shift;
        inodes = le32(sb.data());
        blocks = le32(sb.data() + 4);
        u32 incompat = le32(sb.data() + 96);
        check(!(incompat & (0x1 | 0x8 | 0x10 | 0x10000 | 0x20000)));
        if (incompat & 128)
            blocks |= u64(le32(sb.data() + 336)) << 32;
        check(blocks && blocks <= vol.length / block);
        descSize = (incompat & 128) ? le16(sb.data() + 254) : 32;
        groupInodes = le32(sb.data() + 40);
        inodeSize = le32(sb.data() + 76) ? le16(sb.data() + 88) : 128;
        check(groupInodes && descSize >= 32 && descSize <= block && std::has_single_bit(descSize));
        check(inodeSize >= 128 && inodeSize <= block && std::has_single_bit(inodeSize));
        gdt = u64(block == 1024 ? 2 : 1) * block;
        root = directory(2);
        Mount m{vol.number, {}, {}, {}};
        if (sb[120]) {
            auto end = std::find(sb.begin() + 120, sb.begin() + 136, 0);
            m.label = "LABEL=" + std::string(sb.begin() + 120, end);
        }
        if (le64(sb.data() + 104) || le64(sb.data() + 112)) {
            m.uuid = "UUID=";
            constexpr auto hex = "0123456789abcdef";
            for (unsigned i = 0; i < 16; i++) {
                if (i == 4 || i == 6 || i == 8 || i == 10)
                    m.uuid += '-';
                m.uuid += hex[sb[104 + i] >> 4];
                m.uuid += hex[sb[104 + i] & 15];
            }
        }
        return m;
    }

    std::string mountBoot(const Mount& m) {
        auto find = [](const std::vector<Entry>& es, const char* name) -> u32 {
            for (auto& e : es)
                if (e.name == name)
                    return e.number;
            return 0;
        };
        auto etc = find(root, "etc");
        if (!etc || !find(root, "boot") || !find(root, "usr"))
            return {};
        auto table = find(directory(etc), "fstab");
        if (!table)
            return {};
        auto node = inode(table);
        check(node.regular());
        auto file = contents(node, 65536);
        std::string data(file.bytes, '\0');
        readRegion(disk, file, 0, data.data(), data.size());
        std::string_view lines(data), slash, boot;
        auto field = [](std::string_view& line) {
            auto at = line.find_first_not_of(" \t\r");
            if (at == line.npos)
                return std::string_view{};
            line.remove_prefix(at);
            auto token = line.substr(0, line.find_first_of(" \t\r"));
            line.remove_prefix(token.size());
            return token;
        };
        while (!lines.empty()) {
            auto line = lines.substr(0, lines.find('\n'));
            lines.remove_prefix(line.size() + (line.size() < lines.size()));
            auto source = field(line);
            if (source.empty() || source.front() == '#')
                continue;
            auto path = field(line);
            if (path != "/" && path != "/boot")
                continue;
            auto& slot = path == "/" ? slash : boot;
            if (!slot.empty() || field(line).empty())
                return {};
            slot = source;
        }
        return m.matches(slash) && !m.matches(boot) ? std::string(boot) : std::string{};
    }

    // Only inspect the root that supplied this kernel. A cloud image,
    // an unrelated data volume or a label alone must not opt into GNOME.
    bool ubuntuDesktop() {
        auto child = [](const auto& list, std::string_view name) -> u32 {
            for (const auto& e : list)
                if (e.name == name) return e.number;
            return 0;
        };
        auto etc = child(root, "etc");
        if (!etc || !child(root, "usr")) return false;
        auto entries = directory(etc);
        auto gdm = child(entries, "gdm3"), release = child(entries, "lsb-release");
        if (!gdm || !release || !child(directory(gdm), "custom.conf")) return false;
        auto n = inode(release);
        if (!n.regular()) return false;
        auto file = contents(n, 4096);
        std::string text(file.bytes, '\0');
        readRegion(disk, file, 0, text.data(), text.size());
        return ("\n" + text + "\n").find("\nDISTRIB_ID=Ubuntu\n") != std::string::npos;
    }

    void find(BootMenu& menu) {
        const auto first = menu.entries.size();
        for (const auto& e : root)
            if (e.name == "boot" && inode(e.number).directory()) {
                search(directory(e.number), false, menu);
                break;
            }
        search(root, true, menu);
        try {
            if (first != menu.entries.size() && ubuntuDesktop()) {
                for (size_t i = first; i < menu.entries.size(); ++i) {
                    auto& kernel = menu.entries[i];
                    if (kernel.longKernel && !kernel.arm64 && kernel.initrd.bytes) {
                        kernel.ubuntuDesktop = true;
                        kernel.detail = "Ubuntu Desktop · x86-64 · 硬盘";
                    }
                }
            }
        } catch (InvalidFs&) {
            // Optional distro metadata never invalidates a bootable kernel.
        }
    }
};
} // namespace

void scanDiskLinux(Disk& disk, BootMenu& menu) {
    std::vector<Mount> mounts;
    for (const Volume& volume : volumes(disk)) {
        try {
            Ext ext(disk, volume);
            auto m = ext.open();
            menu.roots.push_back(volume.number);
            if (volume.number)
                mounts.push_back(m);
            ext.find(menu);
            if (volume.number && (!m.label.empty() || !m.uuid.empty()))
                mounts.back().boot = ext.mountBoot(m);
        } catch (InvalidFs&) {
            // Other filesystems, incomplete metadata and unsupported layouts
            // can still contain valid BIOS boot code. Try the next volume.
        }
    }
    for (auto& b : menu.entries) {
        if (b.rootPartition <= 0 || b.title.starts_with("/boot/"))
            continue;
        int target = -1;
        for (auto& root : mounts) {
            if (root.boot.empty())
                continue;
            auto match = [&](const Mount& part) { return part.matches(root.boot); };
            auto at = std::find_if(mounts.begin(), mounts.end(), match);
            if (at == mounts.end() || at->number != b.rootPartition ||
                std::count_if(mounts.begin(), mounts.end(), match) != 1)
                continue;
            if (target >= 0) {
                target = -1;
                break;
            }
            target = root.number;
        }
        if (target > 0) {
            b.rootPartition = target;
            b.separateBoot = true;
        }
    }
}

bool findDiskLinux(Disk& disk, Boot& b) {
    BootMenu menu;
    scanDiskLinux(disk, menu);
    if (menu.entries.empty())
        return false;
    auto current = menu.select(b.architecture(), b.pinned ? b.id : "");
    current.bytes = disk.size();
    current.format = b.format;
    b = std::move(current);
    return true;
}
} // namespace layer

#include "block.h"
#include <algorithm>
#include <cstring>
#include <string_view>

namespace layer {
namespace {
// Only the small, contiguous property files on the Android emulator
// profile are relevant. Never follow links or read host paths. Reject
// unfamiliar geometry, indirect extents and malformed directory entries.
struct ExtProps {
    Disk& disk;
    u64 start = 0, length = 0;
    u32 inodesPerGroup = 0, inodeSize = 0;
    static constexpr u64 block = 4096;

    bool read(u64 off, void* dest, size_t bytes) const {
        if (off > length || bytes > length - off)
            return false;
        disk.read(start + off, dest, bytes);
        return true;
    }

    bool open(bool vendor) {
        length = disk.size();
        if (vendor) {
            u8 hdr[512], part[128];
            if (!read(512, hdr, sizeof(hdr)) || std::memcmp(hdr, "EFI PART", 8) || le64(hdr + 72) != 2 ||
                !le32(hdr + 80) || le32(hdr + 84) != sizeof(part) || !read(1024, part, sizeof(part)) ||
                std::memcmp(part + 56, "v\0e\0n\0d\0o\0r\0\0", 14))
                return false;
            u64 first = le64(part + 32), last = le64(part + 40);
            if (first < 34 || last < first || last >= length / 512)
                return false;
            start = first * 512;
            length = (last - first + 1) * 512;
        }
        u8 sb[256];
        if (!read(1024, sb, sizeof(sb)) || le16(sb + 56) != 0xef53 || le32(sb + 24) != 2 ||
            (le32(sb + 96) & ~0x242u) || le32(sb + 4) > length / block)
            return false;
        inodesPerGroup = le32(sb + 40);
        inodeSize = le16(sb + 88);
        return inodesPerGroup && (inodeSize == 128 || inodeSize == 256);
    }

    bool file(std::initializer_list<std::string_view> path, std::string& data, u64& where) const {
        u32 ino = 2;
        auto next = path.begin();
        for (;;) {
            const bool directory = next != path.end();
            u8 group[32], node[128];
            if (!ino || !read(block + 32ULL * ((ino - 1) / inodesPerGroup), group, sizeof(group)))
                return false;
            u64 record = block * le32(group + 8) + u64((ino - 1) % inodesPerGroup) * inodeSize;
            if (!read(record, node, sizeof(node)) ||
                (le16(node) & 0xf000) != (directory ? 0x4000 : 0x8000) || le32(node + 32) != 0x80000 ||
                le16(node + 40) != 0xf30a || le16(node + 42) != 1 || le16(node + 46) || le32(node + 52) ||
                le16(node + 58) || le32(node + 108))
                return false;
            u32 size = le32(node + 4), pages = le16(node + 56);
            if (!size || size > 16384 || pages != (size + block - 1) / block)
                return false;
            u64 pos = block * le32(node + 60);
            data.resize(size);
            if (!pos || !read(pos, data.data(), size))
                return false;
            if (!directory) {
                where = start + pos;
                return data.find('\0') == std::string::npos;
            }
            ino = 0;
            for (u32 off = 0; off + 8 <= size;) {
                auto* e = reinterpret_cast<const u8*>(data.data() + off);
                u32 len = le16(e + 4);
                if (len < 8 || (len & 3) || len > size - off || e[6] > len - 8)
                    return false;
                if (le32(e) && std::string_view(data.data() + off + 8, e[6]) == *next) {
                    ino = le32(e);
                    break;
                }
                off += len;
            }
            if (!ino)
                return false;
            ++next;
        }
    }
};
} // namespace

// This specific emulator vendor only ships 64-bit services. Its modified
// zygote configuration, however, starts both ABIs from the system image.
// Retain the real vendor and ODM capability lists. Scope the vendor init
// triggers to those lists and advertise the system ABI pair to user apps.
// Keep all installed self-tests, service commands and failure actions intact.
bool BlockBus::useAndroidSystemAbi() {
    Device& v = devices[1];
    v.androidAbi = {};
    if (!devices[0].disk || !v.disk || !devices[0].ro || !v.ro)
        return false;
    ExtProps vendor{*v.disk}, system{*devices[0].disk};
    std::string text;
    u64 offset;
    auto tag = [&]() { return crc32(reinterpret_cast<const u8*>(text.data()), text.size()); };
    // Narrow compatibility fingerprints, not media authentication. Leave
    // other builds alone, even when they also use the ranchu board name.
    if (!system.open(false) || !system.file({"system", "build.prop"}, text, offset) ||
        text.find("\nro.system.product.cpu.abilist32=armeabi-v7a,armeabi\n") == std::string::npos ||
        text.find("\nro.system.product.cpu.abilist64=arm64-v8a\n") == std::string::npos ||
        !vendor.open(true) || !vendor.file({"odm", "etc", "build.prop"}, text, offset) ||
        tag() != 0x55525674 || !vendor.file({"build.prop"}, text, offset) || tag() != 0xb6414efd ||
        text.find("\nro.zygote=zygote64_32\n") == std::string::npos ||
        text.find("\nro.vendor.product.cpu.abilist32=\n") == std::string::npos ||
        text.find("\nro.vendor.product.cpu.abilist64=arm64-v8a\n") == std::string::npos)
        return false;

    Device::GuestView app{offset, "ro.product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi\n"
                                  "ro.product.cpu.abilist32=armeabi-v7a,armeabi\n"
                                  "ro.product.cpu.abilist64=arm64-v8a\n"};
    const auto end = text.find("\nro.product.vendor.brand=");
    if (end == std::string::npos || end <= app.text.size() || text[0] != '#')
        return false;
    app.text.resize(end, '#');

    if (!vendor.file({"etc", "init", "boringssl_self_test.rc"}, text, offset) || tag() != 0x9085819c ||
        !text.starts_with("# "))
        return false;
    const auto length = text.size();
    for (auto abi : {"32", "64"}) {
        auto pos = text.find(std::string("property:ro.product.cpu.abilist") + abi + "=*\n");
        if (pos == std::string::npos)
            return false;
        text.insert(pos + sizeof("property:ro.") - 1, "vendor.");
    }
    // Use only space from the leading comment. Do not resize the file.
    if (text.size() - length + 2 >= text.find('\n'))
        return false;
    text.erase(2, text.size() - length);
    v.androidAbi[0] = std::move(app);
    v.androidAbi[1] = {offset, std::move(text)};
    return true;
}

void BlockBus::Device::readDisk(u64 offset, u8* data, size_t bytes) {
    disk->read(offset, data, bytes);
    if (androidAbi.front().text.empty())
        return;
    for (const auto& view : androidAbi) {
        u64 from = std::max(offset, view.start);
        u64 end = std::min<u64>(offset + bytes, view.start + view.text.size());
        if (from < end)
            std::memcpy(data + (from - offset), view.text.data() + (from - view.start),
                        size_t(end - from));
    }
}
} // namespace layer

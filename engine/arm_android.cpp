#include "block.h"
#include <algorithm>
#include <cstring>
#include <string_view>

namespace layer {
namespace {
// Only read small text files or the one fixed-size, contiguous animation
// archive on this profile. Never follow links or read host paths. Reject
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

    bool file(std::initializer_list<std::string_view> path, std::string& data, u64& where,
              u32 binarySize = 0) const {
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
            if (!size || (directory || !binarySize ? size > 16384 : size != binarySize) ||
                pages != (size + block - 1) / block)
                return false;
            u64 pos = block * le32(node + 60);
            data.resize(size);
            if (!pos || !read(pos, data.data(), size))
                return false;
            if (!directory) {
                where = start + pos;
                return binarySize || data.find('\0') == std::string::npos;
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
    devices[0].guestViews.clear();
    v.guestViews.clear();
    devices[4].guestViews.clear();
    devices[4].guestEnd = 0;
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
    v.guestViews.push_back(std::move(app));
    v.guestViews.push_back({offset, std::move(text)});
    return true;
}

// This particular graphics pack contains an ashmem allocator and a software
// Vulkan driver. Its stock composer tries to import ashmem as a DRM PRIME fd.
// Expose the matching Layer module only after *all* volume checks pass.
bool BlockBus::useAndroidDisplay(std::span<const u8> entry) {
    auto& v = devices[1];
    auto& g = devices[4];
    constexpr size_t archiveBytes = 19734528, trailer = archiveBytes - 25 * 512;
    if (!devices[0].disk || !devices[0].ro || !v.disk || !v.ro || v.guestViews.size() != 2 || !g.disk ||
        !g.ro || !g.guestViews.empty() || g.disk->size() != archiveBytes || entry.size() <= 1024 ||
        entry.size() > 65536 || entry.size() % 512)
        return false;
    ExtProps vendor{*v.disk}, system{*devices[0].disk};
    u64 offset;
    std::string text;
    auto fingerprint = [&] { return crc32(reinterpret_cast<const u8*>(text.data()), text.size()); };
    if (!system.open(false) || !system.file({"system", "build.prop"}, text, offset) ||
        fingerprint() != 0x8471ac8f || !vendor.open(true))
        return false;

    auto views = v.guestViews;
    // This headless emulator vendor has no LCD properties. The framework
    // otherwise gets zero logical density despite HWC reporting 320 dpi.
    auto& props = views.front().text;
    constexpr std::string_view density = "ro.sf.lcd_density=320\n";
    auto padding = props.find('#');
    if (padding == std::string::npos || density.size() >= props.size() - padding)
        return false;
    props.replace(padding, density.size(), density);

    auto replace = [&](std::initializer_list<std::string_view> path, u32 crc, std::string value) {
        if (!vendor.file(path, text, offset) || fingerprint() != crc || value.size() >= text.size())
            return false;
        value.resize(text.size() - 1, ' ');
        value += '\n';
        views.push_back({offset, std::move(value)});
        return true;
    };
    // No goldfish pipe or Cuttlefish modem is attached to the VirtIO board.
    // Keep the sensors service, but don't load its unavailable transport.
    if (!replace({"etc", "sensors", "hals.conf"}, 0x4286ae22, "\n") ||
        !replace({"etc", "init", "rild_goldfish.rc"}, 0x7df4ddb3, "# No cuttlefish modem.\n") ||
        // The legacy camera provider loads the mapper on startup. It can
        // beat the temporary hardware mount when booting an existing disk.
        !replace({"etc", "init", "android.hardware.camera.provider@2.4-service_64.rc"}, 0x3ee151ba,
                 "service vendor.camera-provider-2-4 /vendor/bin/hw/android.hardware.camera.provider@2.4-service_64\n"
                 " interface android.hardware.camera.provider@2.4::ICameraProvider legacy/0\n"
                 " class hal\n disabled\n user cameraserver\n group audio camera input drmrpc\n"
                 " ioprio rt 4\n capabilities SYS_NICE\n task_profiles CameraServiceCapacity MaxPerformance\n") ||
        !replace({"etc", "init", "android.hardware.graphics.allocator@3.0-service.rc"}, 0xf672e494,
                 // Give slow, software-rendered guests time to start SystemUI
                 // and publish services. Keep Android's timeout checks active.
                 "on early-init\n    setprop ro.hw_timeout_multiplier ${ro.boot.hw_timeout_multiplier:-4}\n\n"
                 "service vendor.gralloc-3-0 /vendor/bin/hw/android.hardware.graphics.allocator@3.0-service\n"
                 "    disabled\n    user system\n    group graphics drmrpc\n\n"
                 "on property:init.svc.vendor.hwcomposer-2-3=running\n    start vendor.camera-provider-2-4\n") ||
        !replace({"etc", "init", "android.hardware.graphics.composer@2.3-service.rc"}, 0xc59a8e5f,
                 "service vendor.hwcomposer-2-3 /vendor/bin/hw/android.hardware.graphics.composer@2.3-service\n"
                 "    disabled\n    user system\n    group graphics drmrpc\n    capabilities SYS_NICE\n"
                 "    onrestart restart surfaceflinger\n") ||
        !replace({"bin", "init.ranchu-core.sh"}, 0x2b7855e0,
                 "#!/vendor/bin/sh\nd=/dev/hw;h=/vendor/lib64/hw\n"
                 "setprop service.sf.prime_shader_cache 0\n"
                 "mkdir $d;mount -t tmpfs -o exec tmpfs $d\n"
                 "cp -a $h/* $d/;rm -f $d/*mapper@3*\n"
                 "/system/bin/tar xf /dev/block/vde -C $d || exit 1\n"
                 "mount -o bind $d $h || exit 1\n"
                 "setprop ctl.start vendor.hwcomposer-2-3\nexec $h/alloc2\n#"))
        return false;
    Bytes original(archiveBytes);
    g.disk->read(0, original.data(), original.size());
    if (crc32(original.data(), original.size()) != 0x07fb6ca0 ||
        std::any_of(original.begin() + trailer, original.end(), [](u8 b) { return b != 0; }))
        return false;
    g.guestViews.push_back({trailer, {reinterpret_cast<const char*>(entry.data()), entry.size()}});
    g.guestEnd = std::max<u64>(archiveBytes, trailer + entry.size());
    v.guestViews = std::move(views);
    return true;
}

// The stock boot player must finish 240 frames before it can exit. On the
// software Vulkan path even the black lead-in can outlast system startup.
// Let the same player use its own final loop, interruptible at boot complete.
// Patch only the uncompressed, equal-length playlist and its two ZIP CRCs.
bool BlockBus::useAndroidBootStill() {
    auto& system = devices[0];
    if (!system.disk || !system.ro || !system.guestViews.empty() || !devices[4].guestEnd)
        return false;
    ExtProps fs{*system.disk};
    std::string zip;
    u64 offset;
    if (!fs.open(false) || !fs.file({"system", "media", "bootanimation.zip"}, zip, offset, 2324571) ||
        crc32(reinterpret_cast<const u8*>(zip.data()), zip.size()) != 0xbe8e2526)
        return false;
    constexpr std::string_view original = "800 1280 60\nc 1 0 part0\nc 0 0 part1\n\n";
    constexpr size_t local = 2298180, central = 2324459, data = local + 30 + 8;
    auto* bytes = reinterpret_cast<const u8*>(zip.data());
    if (le32(bytes + local) != 0x04034b50 || le32(bytes + central) != 0x02014b50 ||
        le32(bytes + central + 42) != local || zip.compare(local + 30, 8, "desc.txt") ||
        zip.compare(central + 46, 8, "desc.txt") || zip.compare(data, original.size(), original))
        return false;
    std::string playlist = "800 1280 1\np 0 0 part1\n\n";
    playlist.resize(original.size(), '\n');
    std::string checksum(4, '\0');
    put32(reinterpret_cast<u8*>(checksum.data()),
          crc32(reinterpret_cast<const u8*>(playlist.data()), playlist.size()));
    system.guestViews = {{offset + local + 14, checksum}, {offset + data, std::move(playlist)},
                         {offset + central + 16, checksum}};
    return true;
}

void BlockBus::Device::readDisk(u64 offset, u8* data, size_t bytes) {
    if (!guestEnd) {
        disk->read(offset, data, bytes);
    } else {
        if (offset > guestEnd || bytes > guestEnd - offset)
            throw Error("读取越过虚拟磁盘末尾");
        size_t source = offset < disk->size() ? std::min<u64>(bytes, disk->size() - offset) : 0;
        if (source)
            disk->read(offset, data, source);
        if (source < bytes)
            std::memset(data + source, 0, bytes - source);
    }
    for (const auto& view : guestViews) {
        u64 from = std::max(offset, view.start);
        u64 end = std::min<u64>(offset + bytes, view.start + view.text.size());
        if (from < end)
            std::memcpy(data + (from - offset), view.text.data() + (from - view.start),
                        size_t(end - from));
    }
}
} // namespace layer

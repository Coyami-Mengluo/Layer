#include "media.h"
#include <algorithm>
#include <cstring>
#include <string_view>

namespace layer {
namespace {
using View = std::string_view;

View view(const Bytes& bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

std::string archive(const Bytes& zip) {
    constexpr View name = "META-INF/com/android/metadata";
    const auto* p = zip.data();
    // Only inspect a complete, stored first local entry with a verified CRC.
    // Never unpack a ROM and never follow paths from an archive.
    if (zip.size() >= 30 + name.size() && le16(p + 26) == name.size() &&
        view(zip).substr(30, name.size()) == name && !le16(p + 8) && !(le16(p + 6) & 9)) {
        size_t at = 30 + name.size() + le16(p + 28), length = le32(p + 18);
        if (at <= zip.size() && length <= zip.size() - at && le32(p + 22) == length &&
            le32(p + 14) == crc32(p + at, length)) {
            View metadata = view(zip).substr(at, length);
            bool ota = false, xiaomi = false;
            while (!metadata.empty()) {
                auto line = metadata.substr(0, metadata.find('\n'));
                metadata.remove_prefix(line.size() + (line.size() < metadata.size()));
                ota |= line == "ota-type=AB" || line == "ota-type=BLOCK";
                xiaomi |= line.starts_with("post-build=Xiaomi/") ||
                          line.starts_with("post-build=Redmi/") || line.starts_with("post-build=POCO/");
            }
            if (ota)
                return xiaomi ? "小米系统更新包（OTA），需要对应机型，暂不支持启动"
                              : "Android 系统更新包（OTA），暂不支持启动";
        }
    }
    return "压缩包或手机固件无法直接启动";
}

// Microsoft's UDF-only discs expose just README.TXT via ISO 9660. Require
// an actual El Torito catalog, UDF recognition sequence and Windows loader.
// No volume label, extension or arbitrary unbounded search is used.
template <class Source> std::string identify(Source& src, u64 size) {
    if (size < 512)
        return {};
    auto read = [&](u64 at, size_t n) {
        Bytes data(n);
        src.read(at, data.data(), n);
        return data;
    };
    auto head = read(0, 512);
    auto magic = view(head);
    if (magic.starts_with("ANDROID!") || magic.starts_with("VNDRBOOT") || le32(head.data()) == 0xed26ff3a)
        return "Android 分区镜像，需要完整虚拟机磁盘";
    if (magic.starts_with("CrAU") && (head[11] == 1 || head[11] == 2) &&
        std::all_of(head.begin() + 4, head.begin() + 11, [](u8 b) { return !b; }))
        return "Android OTA 更新数据，无法直接启动";
    if (magic.starts_with("PK\x03\x04"))
        return archive(read(0, size_t(std::min<u64>(size, 16384))));
    if (magic.starts_with("QFI\xfb") || size < 22 * 2048)
        return {};
    auto primary = read(16 * 2048, 7);
    if (!view(primary).starts_with("\1CD001\1"))
        return {};
    auto ids = read(17 * 2048, 5 * 2048);
    auto v = view(ids);
    if (ids[0] != 0 || v.substr(1, 5) != "CD001" || v.substr(7, 23) != "EL TORITO SPECIFICATION" ||
        v.substr(4097, 5) != "BEA01" || (v.substr(6145, 5) != "NSR02" && v.substr(6145, 5) != "NSR03") ||
        v.substr(8193, 5) != "TEA01")
        return {};
    u64 catalog = u64(le32(ids.data() + 71)) * 2048;
    if (!catalog || catalog > size - 64)
        return {};
    auto c = read(catalog, 64);
    u16 sum = 0;
    for (unsigned i = 0; i < 32; i += 2)
        sum += le16(c.data() + i);
    if (sum || c[0] != 1 || c[1] || le16(c.data() + 30) != 0xaa55 || c[32] != 0x88 || c[33])
        return {};
    u64 start = u64(le32(c.data() + 40)) * 2048;
    u32 n = std::min(16384u, u32(le16(c.data() + 38)) * 512);
    if (!start || n < 512 || start > size - n)
        return {};
    auto loader = read(start, n);
    auto code = view(loader);
    if (code.find("CDBOOT:") != View::npos && code.find("BOOTMGR") != View::npos &&
        code.find("BOOTFIX.BIN") != View::npos)
        return "Windows 启动盘（UDF），暂不支持启动";
    return {};
}
} // namespace

std::string packageIssue(const std::string& path) {
    File prefix(path);
    return identify(prefix, prefix.size);
}

std::string packageIssue(Image& img) {
    return identify(img, img.size());
}
} // namespace layer

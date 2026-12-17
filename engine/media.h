// Layer · portable disk reader. Only named local files, never guest-supplied paths.
#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace layer {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i8 = int8_t;
using i16 = int16_t;
using i32 = int32_t;
using i64 = int64_t;
using Bytes = std::vector<u8>;
Bytes inflateCluster(const Bytes& source, size_t size);
bool gzipArmPrefix(const u8* data, size_t size);
Bytes inflateKernel(const Bytes& source);
u32 crc32(const u8* data, size_t size);

struct Error : std::runtime_error {
    using runtime_error::runtime_error;
};

inline u16 le16(const u8* p) {
    return p[0] | (p[1] << 8);
}

inline u32 le32(const u8* p) {
    return le16(p) | (u32(le16(p + 2)) << 16);
}

inline u64 le64(const u8* p) {
    return le32(p) | (u64(le32(p + 4)) << 32);
}

inline void put16(u8* p, u16 v) {
    p[0] = u8(v);
    p[1] = u8(v >> 8);
}

inline void put32(u8* p, u32 v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

inline void put64(u8* p, u64 v) {
    put32(p, v);
    put32(p + 4, v >> 32);
}

struct File {
    std::unique_ptr<FILE, int (*)(FILE*)> f{nullptr, &std::fclose};
    u64 size = 0;
    explicit File(const std::string& path, const char* mode = "rb");
    void read(u64 at, void* data, size_t n) const;
    void write(u64 at, const void* data, size_t n);
    void flush();
    void sync();
};

// Restricted, read-only QCOW2 decoder. Writes go to our private block store instead.
class Image {
    File file;
    u64 length = 0;
    u32 bits = 0;
    u64 l1 = 0, l1Count = 0, mask = 0;
    u64 table(u64 at, bool data = false);

    struct Cluster {
        u64 tag = UINT64_MAX;
        Bytes bytes;
    };

    // One L1 page and 31 L2 pages, allocated only on demand. The prime
    // number of L2 slots spreads even power-of-two cluster strides.
    std::array<Cluster, 32> tables;
    std::vector<Cluster> recent;
    unsigned next = 0;
    const Bytes& decompress(u64 descriptor);
    void header(const u8* h);

  public:
    explicit Image(const std::string& path);

    u64 size() const { return length; }

    bool qcow() const { return bits != 0; }

    void read(u64 at, void* data, size_t n);
    Bytes read(u64 at, size_t n);
};

// Imported media always use read-only Image plus optional copy-on-write.
// Only a new app-owned blank file can use the sparse raw path.
class Disk {
    Disk* parent = nullptr;
    u64 origin = 0, length = 0;
    bool writeWindow = false;
    Image* base = nullptr;
    File* raw = nullptr;
    std::unique_ptr<File> delta;
    std::unordered_map<u32, u64> map;
    static constexpr unsigned Page = 4096;

  public:
    explicit Disk(Image& img, const std::string& changes = "");
    Disk(Disk& container,u64 offset,u64 bytes,bool writable);

    struct PrivateBlank {
        File& file;
    };

    explicit Disk(PrivateBlank blank);

    bool writable() const { return parent ? writeWindow : raw || bool(delta); }

    u64 size() const { return parent ? length : raw ? raw->size : base->size(); }

    void read(u64 at, void* dst, size_t n);
    void write(u64 at, const void* src, size_t n);
    void flush();
    void sync();
};

struct Piece {
    u64 start = 0;
    u32 bytes = 0;
};

struct Region {
    u64 start;
    u32 bytes;
    std::vector<Piece> pieces;

    Region(u64 from = 0, u32 size = 0) : start(from), bytes(size) {}
};

struct Boot {
    enum Kind { Unknown, Floppy, Hard, Optical, Kernel, Unsupported } kind = Unknown;

    std::string format, detail;
    u64 bytes = 0, sector = 0, sectors = 0;
    u16 segment = 0x7c0, count = 1;
    u8 emulation = 0;

    // The low three bits are shared with Guest. A single image may offer
    // separate kernels of the same word size but different instruction sets.
    enum Target : unsigned { Auto = 0, I386 = 1, Amd64 = 2, Aarch64 = 4, Any64 = Amd64 | Aarch64 };

    unsigned choices = 0, debianTargets = 0, androidTargets = 0;
    bool longKernel = false, alpine = false, debianInstaller = false, androidX86 = false;
    bool arm64 = false, compressedArm = false, androidBoot = false;
    int rootPartition = -1;
    bool separateBoot = false, casper = false, ubuntuDesktop = false;
    bool openHarmony = false, huaweiUpdate = false;
    std::array<Region,6> volumes{};
    // IDs are generated locally. An incoming selection only indexes the
    // candidates discovered on this medium, never a path or byte offset.
    std::string id, title;
    bool pinned = false;

    Target architecture() const {
        return kind != Kernel ? Auto : arm64 ? Aarch64 : longKernel ? Amd64 : I386;
    }

    bool armHeader(const u8* h, u32 length);

    bool diskLinux() const { return kind == Kernel && rootPartition >= 0; }

    std::string defaultArgs(bool writable) const;

    Region linuxImage, initrd;

    bool bootable() const { return kind != Unknown && kind != Unsupported; }

    std::string description() const;
};

struct BootMenu {
    static constexpr size_t maxKernels = 24;
    std::vector<Boot> entries;
    std::vector<int> roots;
    Boot rejected;
    Boot select(unsigned target = Boot::Auto, const std::string& id = {}) const;
    std::string description() const;
};

BootMenu scan(Image& img);
bool openHarmonyTar(Image& img,Boot& boot);
bool huaweiUpdateApp(Image& img,Boot& boot);
enum class AndroidPart { Complete, Kernel, Init };
// A zero size means a partial Android import; do not let that establish bootability.
std::string androidBootLayout(const Bytes& header, u64 size, Boot& boot,
                              AndroidPart part = AndroidPart::Complete);
Boot inspect(Image& img, unsigned target = Boot::Auto, const std::string& id = {});
// Reports only positive identifications. A short prefix never establishes
// that a complete image is bootable.
std::string packageIssue(const std::string& path);
std::string packageIssue(Image& img);
} // namespace layer

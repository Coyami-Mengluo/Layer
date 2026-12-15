#include "media.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <span>

namespace layer {
namespace {
// RFC 1951, raw DEFLATE. The container supplies the input bounds and the exact
// output size. Never grow an output buffer based on a code in the bitstream.
[[noreturn]] void invalid() {
    throw Error("损坏的 DEFLATE 数据");
}

class Bits {
    std::span<const u8> bytes;
    size_t pos = 0;
    u32 pending = 0, count = 0;

  public:
    explicit Bits(std::span<const u8> data) : bytes(data) {}

    size_t consumed() const { return pos; }

    u32 take(unsigned n) {
        while (count < n) {
            if (pos == bytes.size())
                invalid();
            pending |= u32(bytes[pos++]) << count;
            count += 8;
        }
        u32 result = pending & ((1u << n) - 1);
        pending >>= n;
        count -= n;
        return result;
    }

    void stored(u8* dst, size_t n) {
        if (count || n > bytes.size() - pos)
            invalid();
        std::memcpy(dst, bytes.data() + pos, n);
        pos += n;
    }

    void align() {
        pending = 0;
        count = 0;
    }
};

struct Codebook {
    std::array<u16, 16> counts{};
    std::array<u16, 288> symbols{};
    int longest = 0;

    void build(const u8* lengths, unsigned n, bool complete = false) {
        if (n > symbols.size())
            invalid();
        counts.fill(0);
        longest = 0;
        for (unsigned i = 0; i < n; i++) {
            u8 len = lengths[i];
            if (len > 15)
                invalid();
            if (len) {
                ++counts[len];
                longest = std::max(longest, int(len));
            }
        }
        int unused = 1;
        unsigned start = 0;
        std::array<unsigned, 16> index{};
        for (int len = 1; len <= longest; len++) {
            unused = 2 * unused - counts[len];
            if (unused < 0)
                invalid();
            index[len] = start;
            start += counts[len];
        }
        if (unused && (complete || longest > 1))
            invalid();
        for (unsigned i = 0; i < n; i++)
            if (lengths[i])
                symbols[index[lengths[i]]++] = u16(i);
    }

    unsigned read(Bits& bits) const {
        // Huffman codes are sent most-significant bit first inside the
        // least-significant-bit-first fields of a DEFLATE block.
        unsigned value = 0, first = 0, index = 0;
        for (int len = 1; len <= longest; len++) {
            value = (value << 1) | bits.take(1);
            if (value >= first && value - first < counts[len])
                return symbols[index + value - first];
            first = (first + counts[len]) << 1;
            index += counts[len];
        }
        invalid();
    }
};

void fixed(Codebook& literals, Codebook& offsets) {
    std::array<u8, 288> lengths{};
    for (unsigned i = 0; i < lengths.size(); i++)
        lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    literals.build(lengths.data(), 288);
    lengths.fill(5);
    offsets.build(lengths.data(), 32);
}

void dynamic(Bits& bits, Codebook& literals, Codebook& offsets) {
    unsigned lit = 257 + bits.take(5), dist = 1 + bits.take(5), n = 4 + bits.take(4);
    if (lit > 286)
        invalid();
    constexpr u8 order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    u8 alphabet[19]{};
    for (unsigned i = 0; i < n; i++)
        alphabet[order[i]] = u8(bits.take(3));
    Codebook lengths;
    lengths.build(alphabet, 19, true);
    std::array<u8, 318> tree{};
    for (unsigned i = 0; i < lit + dist;) {
        unsigned symbol = lengths.read(bits);
        if (symbol < 16) {
            tree[i++] = u8(symbol);
            continue;
        }
        if (symbol == 16 && !i)
            invalid();
        unsigned repeat = symbol == 16   ? 3 + bits.take(2)
                          : symbol == 17 ? 3 + bits.take(3)
                                         : 11 + bits.take(7);
        if (repeat > lit + dist - i)
            invalid();
        u8 v = symbol == 16 ? tree[i - 1] : 0;
        std::fill_n(tree.begin() + i, repeat, v);
        i += repeat;
    }
    if (!tree[256])
        invalid();
    literals.build(tree.data(), lit);
    offsets.build(tree.data() + lit, dist);
}

enum class Mode { Cluster, Exact, Prefix };

Bytes inflate(std::span<const u8> src, size_t size, Mode mode) {
    if (!size)
        invalid();
    Bits bits(src);
    Bytes dst(size);
    size_t filled = 0;
    bool last;
    do {
        last = bits.take(1);
        unsigned type = bits.take(2);
        if (type == 3)
            invalid();
        if (!type) {
            bits.align();
            unsigned n = bits.take(16);
            if ((n ^ bits.take(16)) != 65535)
                invalid();
            if (n > size - filled) {
                if (mode != Mode::Prefix)
                    invalid();
                n = unsigned(size - filled);
            }
            bits.stored(dst.data() + filled, n);
            filled += n;
            if (mode == Mode::Prefix && filled == size)
                return dst;
            continue;
        }
        Codebook literals, offsets;
        if (type == 1)
            fixed(literals, offsets);
        else
            dynamic(bits, literals, offsets);
        for (;;) {
            if (mode == Mode::Prefix && filled == size)
                return dst;
            unsigned code = literals.read(bits);
            if (code == 256)
                break;
            if (filled >= size || code > 285)
                invalid();
            if (code < 256) {
                dst[filled++] = u8(code);
                continue;
            }
            constexpr unsigned base[] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
            unsigned n = code - 257;
            unsigned length = base[n] + bits.take(n < 8 || n == 28 ? 0 : (n / 4 - 1));
            unsigned d = offsets.read(bits);
            if (d >= 30)
                invalid();
            unsigned extra = d < 4 ? 0 : d / 2 - 1;
            unsigned distance = d < 4 ? d + 1 : (((2 + (d & 1)) << extra) + 1 + bits.take(extra));
            if (!distance || distance > filled)
                invalid();
            if (length > size - filled) {
                if (mode != Mode::Prefix)
                    invalid();
                length = unsigned(size - filled);
            }
            // A DEFLATE match can repeat bytes it is about to produce.
            // Copy only the initialized prefix, doubling it until the
            // match fits. Neither memcpy range ever overlaps the other.
            if (distance == 1) {
                std::memset(dst.data() + filled, dst[filled - 1], length);
                filled += length;
            } else {
                while (length) {
                    unsigned chunk = std::min(length, distance);
                    std::memcpy(dst.data() + filled, dst.data() + filled - distance, chunk);
                    filled += chunk;
                    length -= chunk;
                    distance += chunk;
                }
            }
        }
    } while (!last);
    if (filled != size || (mode == Mode::Exact && bits.consumed() != src.size()))
        invalid();
    return dst;
}
} // namespace

Bytes inflateCluster(const Bytes& src, size_t size) {
    if (size > 2 * 1024 * 1024)
        invalid();
    return inflate(src, size, Mode::Cluster);
}

u32 crc32(const u8* data, size_t size) {
    static const auto table = []() {
        std::array<u32, 256> t{};
        for (unsigned n = 0; n < t.size(); n++) {
            u32 value = n;
            for (int k = 0; k < 8; k++)
                value = (value >> 1) ^ ((value & 1) ? 0xedb88320u : 0);
            t[n] = value;
        }
        return t;
    }();
    u32 crc = ~0u;
    for (size_t i = 0; i < size; i++)
        crc = (crc >> 8) ^ table[(crc ^ data[i]) & 255];
    return ~crc;
}

namespace {
size_t gzipStart(const u8* p, size_t end) {
    if (end < 10)
        invalid();
    u8 flags = p[3];
    if (le16(p) != 0x8b1f || p[2] != 8 || (flags & 0xe0))
        invalid();
    size_t pos = 10;
    if (flags & 4) {
        if (end - pos < 2)
            invalid();
        pos += 2 + le16(p + pos);
    }
    for (unsigned flag : {8u, 16u})
        if (flags & flag) {
            while (pos < end && p[pos])
                ++pos;
            ++pos;
        }
    if (flags & 2) {
        if (pos > end || end - pos < 2 || u16(crc32(p, pos)) != le16(p + pos))
            invalid();
        pos += 2;
    }
    if (pos >= end)
        invalid();
    return pos;
}
} // namespace

// Inspect only the first 64 output bytes of a small, bounded prefix. A gzip
// magic number alone also matches initrds. A full CRC check follows at boot.
bool gzipArmPrefix(const u8* data, size_t size) {
    try {
        const size_t pos = gzipStart(data, size);
        auto h = inflate({data + pos, size - pos}, 64, Mode::Prefix);
        return le32(h.data() + 56) == 0x644d5241;
    } catch (const Error&) {
        return false;
    }
}

// Accept Image.gz directly or inside an EFI zboot wrapper. Never execute EFI.
Bytes inflateKernel(const Bytes& file) {
    if (file.size() < 19 || file.size() > (128u << 20))
        invalid();
    auto* p = file.data();
    size_t length = file.size();
    if (le16(p) != 0x8b1f) {
        if (file.size() < 64 || le32(p + 4) != 0x676d697a || le32(p + 24) != 0x70697a67)
            throw Error("需要 gzip 格式的内核");
        u32 start = le32(p + 8);
        length = le32(p + 12);
        if (start < 64 || start > file.size() || length < 19 || length > file.size() - start)
            throw Error("zboot 数据不完整");
        p += start;
    }
    size_t end = length - 8, pos = gzipStart(p, end);
    u32 bytes = le32(p + end + 4);
    if (bytes < 4096 || bytes > 128 * 1024 * 1024)
        throw Error("ARM64 解压大小无效");
    Bytes data = inflate({p + pos, end - pos}, bytes, Mode::Exact);
    if (crc32(data.data(), data.size()) != le32(p + end))
        throw Error("ARM64 内核校验失败");
    return data;
}
} // namespace layer

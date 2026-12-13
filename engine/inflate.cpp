#include "media.h"
#include <algorithm>
#include <array>

namespace layer {
namespace {
// RFC 1951, raw DEFLATE. The container supplies the input bounds and the exact
// output size. Never grow an output buffer based on a code in the bitstream.
[[noreturn]] void invalid() {
    throw Error("损坏的 QCOW2 压缩簇");
}

class Bits {
    const Bytes& bytes;
    size_t pos = 0;
    u32 pending = 0, count = 0;

  public:
    explicit Bits(const Bytes& data) : bytes(data) {}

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
} // namespace

Bytes inflateCluster(const Bytes& src, size_t size) {
    if (size > 2 * 1024 * 1024 || !size)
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
            if ((n ^ bits.take(16)) != 65535 || n > size - filled)
                invalid();
            for (unsigned i = 0; i < n; i++)
                dst[filled++] = u8(bits.take(8));
            continue;
        }
        Codebook literals, offsets;
        if (type == 1)
            fixed(literals, offsets);
        else
            dynamic(bits, literals, offsets);
        for (;;) {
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
            if (!distance || distance > filled || length > size - filled)
                invalid();
            for (unsigned i = 0; i < length; i++) {
                dst[filled] = dst[filled - distance];
                ++filled;
            }
        }
    } while (!last);
    if (filled != size)
        invalid();
    return dst;
}
} // namespace layer

#include "arm64.h"
#include "vm.h"
#include <cmath>

namespace layer {
void Arm64::vector(u32 i) {
    // ID_AA64ISAR0_EL1 advertises no crypto extensions. Libraries may still
    // probe PMULL.1Q, AES or SHA instructions and handle SIGILL in user space.
    // Let the guest take its undefined-instruction vector at the faulting PC.
    if ((i & 0xbfe0fc00) == 0x0ee0e000 || (i & 0xffffcc00) == 0x4e284800 ||
        (i & 0xffe08c00) == 0x5e000000 || (i & 0xffffcc00) == 0x5e280800 ||
        (i & 0xff000000) == 0xce000000) {
        exception(1u << 25, 0, here);
        return;
    }
    unsigned d = i & 31, n = (i >> 5) & 31, r = (i >> 16) & 31;
    bool q = i & (1 << 30), u = i & (1 << 29);
    const auto a = vec[n], b = vec[r], dest = vec[d];
    Vec out{};
    unsigned bits = 8 << ((i >> 22) & 3), width = q ? 128 : 64;
    auto lane = [](const Vec& v, unsigned j, unsigned w) {
        return ((j * w < 64 ? v.lo : v.hi) >> ((j * w) & 63)) & mask(w);
    };
    auto put = [&](unsigned j, unsigned w, u64 value) {
        u64& v = j * w < 64 ? out.lo : out.hi;
        unsigned pos = (j * w) & 63;
        v = (v & ~(mask(w) << pos)) | ((value & mask(w)) << pos);
    };
    auto expandFloat = [](unsigned imm) {
        double val = std::ldexp(1.0 + double(imm & 15) / 16.0, int(((imm >> 4) & 7) ^ 4) - 3);
        return imm & 128 ? -val : val;
    };
    auto toInteger = [](double x, unsigned w, bool uns) -> u64 {
        double hi = std::ldexp(1.0, int(w - !uns));
        if (std::isnan(x))
            return 0;
        if (x >= hi)
            return mask(w - !uns);
        if (x <= (uns ? 0 : -hi))
            return uns ? 0 : 1ULL << (w - 1);
        return uns ? u64(x) : u64(i64(x));
    };
    u32 tag = i & 0xbf20fc00;
    if ((i & 0xbf3ffc00) == 0x2e200800 || (i & 0xbf3ffc00) == 0x0e200800 ||
        (i & 0xbffffc00) == 0x0e201800) {
        unsigned group = u ? 32 : (i & 4096) ? 16 : 64;
        if (bits >= group)
            unsupported("SIMD reverse width");
        for (unsigned j = 0; j < width / bits; j++)
            put(j, bits, lane(a, j ^ (group / bits - 1), bits));
    } else if ((i & 0xbfe08400) == 0x2e000000) {
        unsigned off = (i >> 11) & 15;
        for (unsigned j = 0; j < width / 8; j++) {
            unsigned index = j + off;
            put(j, 8, lane(index < width / 8 ? a : b, index % (width / 8), 8));
        }
    } else if ((i & 0x9f20fc00) == 0x0e201c00) {
        unsigned kind = ((i >> 22) & 3) + (u ? 4 : 0);
        auto action = [&](u64 a, u64 b, u64 old) {
            switch (kind) {
                case 0:
                    return a & b;
                case 1:
                    return a & ~b;
                case 2:
                    return a | b;
                case 3:
                    return a | ~b;
                case 4:
                    return a ^ b;
                case 5:
                    return (old & a) | (~old & b);
                case 6:
                    return (b & a) | (~b & old);
                default:
                    return (~b & a) | (b & old);
            }
        };
        out = {action(a.lo, b.lo, dest.lo), q ? action(a.hi, b.hi, dest.hi) : 0};
    } else if ((i & 0xbfe0fc00) == 0x0e000400 || (i & 0xffe0fc00) == 0x5e000400 ||
               (i & 0xbfe0fc00) == 0x0e000c00) {
        if (!(r & 15))
            unsupported("SIMD duplicate");
        unsigned log = std::countr_zero(r);
        unsigned w = 8 << log;
        u64 v = i & 2048 ? get(n) : lane(a, r >> (log + 1), w);
        unsigned count = i & (1 << 28) ? 1 : width / w;
        for (unsigned j = 0; j < count; j++)
            put(j, w, v);
    } else if (((i & 0x9f800400) == 0x0f000400 && (i & 0x00780000)) ||
               (i & 0xdfc00400) == 0x5f400400) {
        unsigned imm = (i >> 16) & 127, w = 1u << (31 - std::countl_zero(imm));
        unsigned k = (i >> 11) & 31;
        if (k == 20 && w <= 32) {
            for (unsigned j = 0; j < 64 / w; j++) {
                auto v = lane(a, j + (q ? 64 / w : 0), w);
                put(j, 2 * w, (u ? v : u64(sign(v, w))) << (imm - w));
            }
            vec[d] = out;
            return;
        }
        if (k == 16 && w <= 32 && !u) {
            if (q)
                out = dest;
            for (unsigned j = 0; j < 64 / w; j++)
                put(j + (q ? 64 / w : 0), w, lane(a, j, 2 * w) >> (2 * w - imm));
            vec[d] = out;
            return;
        }
        for (unsigned j = 0; j < (i & (1 << 28) ? 1 : width / w); j++) {
            u64 v = lane(a, j, w), o = lane(dest, j, w);
            if (k == 0 || k == 2) {
                unsigned shift = 2 * w - imm;
                v = u ? (shift == 64 ? 0 : v >> shift) : u64(sign(v, w) >> std::min(63u, shift));
                if (k == 2)
                    v += o;
            } else if (k == 10) {
                v <<= (imm - w);
                if (u)
                    v |= o & mask(imm - w);
            } else if (k == 8 && u) {
                unsigned shift = 2 * w - imm;
                v = (shift == 64 ? 0 : v >> shift) | (o & ~mask(w - shift));
            } else
                unsupported("SIMD shift");
            put(j, w, v);
        }
    } else if ((i & 0xbf3ffc00) == 0x0e212800 && bits <= 32) {
        if (q)
            out = dest;
        for (unsigned j = 0; j < 64 / bits; j++)
            put(j + (q ? 64 / bits : 0), bits, lane(a, j, 2 * bits));
    } else if ((i & 0x9f3ffc00) == 0x0e303800 && bits <= 32 && (q || bits != 32)) {
        // SADDLV/UADDLV reduce all lanes into one double-width scalar.
        u64 sum = 0;
        for (unsigned j = 0; j < width / bits; j++) {
            u64 value = lane(a, j, bits);
            sum += u ? value : u64(sign(value, bits));
        }
        out.lo = sum & mask(2 * bits);
    } else if ((i & 0x9f3efc00) == 0x0e30a800 || (i & 0xbf3ffc00) == 0x0e31b800 ||
               (i & 0xfffffc00) == 0x5ef1b800) {
        u64 best = lane(a, 0, bits);
        for (unsigned j = 1; j < width / bits; j++) {
            auto v = lane(a, j, bits);
            if (i & 4096)
                best += v;
            else if ((u ? best < v : sign(best, bits) < sign(v, bits)) != bool(i & 65536))
                best = v;
        }
        out.lo = best & mask(bits);
    } else if ((i & 0x9f20dc00) == 0x0e204000 && bits <= 32) {
        if (q)
            out = dest;
        for (unsigned j = 0; j < 64 / bits; j++) {
            u64 x = lane(a, j, 2 * bits), y = lane(b, j, 2 * bits);
            u64 result = (i & 8192) ? x - y : x + y;
            if (u)
                result += 1ULL << (bits - 1);
            put(j + (q ? 64 / bits : 0), bits, result >> bits);
        }
    } else if ((i & 0x9f3fbc00) == 0x0e202800 && bits <= 32) {
        for (unsigned j = 0; j < width / (2 * bits); j++) {
            u64 x = lane(a, 2 * j, bits), y = lane(a, 2 * j + 1, bits);
            u64 result = u ? x + y : u64(sign(x, bits)) + u64(sign(y, bits));
            if (i & 16384)
                result += lane(dest, j, 2 * bits);
            put(j, 2 * bits, result);
        }
    } else if ((i & 0xbffffc00) == 0x2e205800) {
        out = {~a.lo, q ? ~a.hi : 0};
    } else if ((i & 0x9f20dc00) == 0x0e201000 && bits <= 32) {
        // ADDW/SUBW widen only the second operand. Q selects its high half.
        for (unsigned j = 0; j < 64 / bits; j++) {
            u64 x = lane(a, j, 2 * bits);
            u64 y = lane(b, j + (q ? 64 / bits : 0), bits);
            if (!u)
                y = u64(sign(y, bits));
            put(j, 2 * bits, (i & 8192) ? x - y : x + y);
        }
    } else if (((i & 0x9f20dc00) == 0x0e200000 || (i & 0x9f20fc00) == 0x0e20c000) && bits <= 32) {
        for (unsigned j = 0; j < 64 / bits; j++) {
            unsigned k = j + (q ? 64 / bits : 0);
            u64 x = lane(a, k, bits), y = lane(b, k, bits);
            if (!u) {
                x = u64(sign(x, bits));
                y = u64(sign(y, bits));
            }
            put(j, 2 * bits, (i & 32768) ? x * y : (i & 8192) ? x - y : x + y);
        }
    } else if ((i & 0xbffffc00) == 0x0e617800 || (i & 0xbffffc00) == 0x0e616800) {
        if (i & 4096) {
            for (unsigned j = 0; j < 2; j++)
                put(j, 64,
                    std::bit_cast<u64>(double(std::bit_cast<float>(u32(lane(a, j + (q ? 2 : 0), 32))))));
        } else {
            if (q)
                out = dest;
            for (unsigned j = 0; j < 2; j++)
                put(j + (q ? 2 : 0), 32,
                    std::bit_cast<u32>(float(std::bit_cast<double>(lane(a, j, 64)))));
        }
    } else if ((i & 0x9f20c400) == 0x0e20c400 || (i & 0xffa0fc00) == 0x7ea0d400 ||
               (i & 0x8fbffc00) == 0x0e21d800 ||
               (i & 0x8fbffc00) == 0x0ea1b800 || (i & 0xffbffc00) == 0x7e30d800) {
        bool dbl = i & 0x400000, scalar = i & 0x10000000;
        if ((dbl || scalar) && !q)
            unsupported("SIMD FP width");
        unsigned w = dbl ? 64 : 32, count = width / w;
        u32 kind = i & 0xbfa0fc00;
        auto calc = [&]<typename F>(F) {
            using B = std::conditional_t<sizeof(F) == 8, u64, u32>;
            auto elem = [&](const Vec& v, unsigned k) { return std::bit_cast<F>(B(lane(v, k, w))); };
            for (unsigned j = 0; j < (scalar ? 1 : count); j++) {
                F x = elem(a, j), y = elem(b, j), result;
                if ((i & 0x8fbffc00) == 0x0e21d800) {
                    u64 v = lane(a, j, w);
                    result = u ? F(v) : F(sign(v, w));
                } else if ((i & 0x8fbffc00) == 0x0ea1b800) {
                    put(j, w, toInteger(x, w, u));
                    continue;
                } else if ((i & 0xafa0fc00) == 0x2ea0d400) // FABD, vector or scalar
                    result = std::abs(x - y);
                else if (scalar)
                    result = elem(a, 0) + elem(a, 1);
                else
                    switch (kind) {
                        case 0x2e20dc00:
                            result = x * y;
                            break;
                        case 0x2e20fc00:
                            result = x / y;
                            break;
                        case 0x0e20d400:
                            result = x + y;
                            break;
                        case 0x0ea0d400:
                            result = x - y;
                            break;
                        case 0x0e20f400:
                        case 0x0e20c400:
                            result = std::fmax(x, y);
                            break;
                        case 0x0ea0f400:
                        case 0x0ea0c400:
                            result = std::fmin(x, y);
                            break;
                        case 0x0e20cc00:
                            result = std::fma(x, y, elem(dest, j));
                            break;
                        case 0x0ea0cc00:
                            result = std::fma(-x, y, elem(dest, j));
                            break;
                        case 0x2e20d400: {
                            const auto& src = j < count / 2 ? a : b;
                            unsigned k = (2 * j) % count;
                            result = elem(src, k) + elem(src, k + 1);
                            break;
                        }
                        case 0x0e20e400:
                            put(j, w, x == y ? ~0ULL : 0);
                            continue;
                        case 0x2e20e400:
                            put(j, w, x >= y ? ~0ULL : 0);
                            continue;
                        case 0x2ea0e400:
                            put(j, w, x > y ? ~0ULL : 0);
                            continue;
                        default:
                            unsupported("SIMD floating-point");
                    }
                put(j, w, std::bit_cast<B>(result));
            }
        };
        if (dbl)
            calc(double{});
        else
            calc(float{});
    } else if ((i & 0x9f200400) == 0x0e200400 || (i & 0xdfe0f400) == 0x5ee08400 ||
               (i & 0xdfe0f400) == 0x5ee03400 || (i & 0xdfe0fc00) == 0x5ee04400) {
        for (unsigned j = 0; j < (i & (1 << 28) ? 1 : width / bits); j++) {
            u64 x = lane(a, j, bits), y = lane(b, j, bits), z;
            switch (tag & 0xfc00) {
                case 0x4400: {
                    int amt = i8(y);
                    if (amt >= 0)
                        z = amt >= 64 ? 0 : x << amt;
                    else
                        z = u ? (-amt >= 64 ? 0 : x >> (-amt)) : u64(sign(x, bits) >> std::min(63, -amt));
                    break;
                }
                case 0x8400:
                    z = u ? x - y : x + y;
                    break;
                case 0x8c00:
                    z = (u ? x == y : bool(x & y)) ? ~0ULL : 0;
                    break;
                case 0x3400:
                    z = (u ? x > y : sign(x, bits) > sign(y, bits)) ? ~0ULL : 0;
                    break;
                case 0x3c00:
                    z = (u ? x >= y : sign(x, bits) >= sign(y, bits)) ? ~0ULL : 0;
                    break;
                case 0x9400:
                    z = u ? lane(dest, j, bits) - x * y : lane(dest, j, bits) + x * y;
                    break;
                case 0x7400:
                case 0x7c00:
                    z = (u ? x > y : sign(x, bits) > sign(y, bits)) ? x - y : y - x;
                    if (i & 2048)
                        z += lane(dest, j, bits);
                    break;
                case 0x9c00:
                    z = x * y;
                    break;
                case 0xa400:
                case 0xac00:
                case 0xbc00: {
                    unsigned count = width / bits;
                    auto& source = j < count / 2 ? a : b;
                    x = lane(source, (2 * j) % count, bits);
                    y = lane(source, (2 * j) % count + 1, bits);
                    if ((tag & 0xfc00) == 0xbc00) {
                        z = x + y;
                        break;
                    }
                    [[fallthrough]];
                }
                case 0x6400:
                case 0x6c00:
                    z = (u ? x > y : sign(x, bits) > sign(y, bits)) != bool(tag & 2048) ? x : y;
                    break;
                default:
                    unsupported("SIMD arithmetic");
            }
            put(j, bits, z);
        }
    } else if ((i & 0xffe08400) == 0x6e000400 || (i & 0xffe0fc00) == 0x4e001c00) {
        if (!(r & 15))
            unsupported("SIMD insert");
        unsigned log = std::countr_zero(r), w = 8 << log;
        u64 v = u ? lane(a, ((i >> 11) & 15) >> log, w) : get(n);
        out = dest;
        put(r >> (log + 1), w, v);
    } else if ((i & 0x9fe0fc00) == 0x0e003c00 || (i & 0x9fe0fc00) == 0x0e002c00) {
        if (!(r & 15))
            unsupported("SIMD extract");
        unsigned log = std::countr_zero(r), w = 8 << log;
        u64 v = lane(a, r >> (log + 1), w);
        set(d, i & 4096 ? v : u64(sign(v, w)), q);
        return;
    } else if ((i & 0x9ff80400) == 0x0f000400) {
        unsigned imm = ((i >> 11) & 224) | ((i >> 5) & 31), mode = (i >> 12) & 15, w;
        u64 v;
        if (mode < 8) {
            w = 32;
            v = u64(imm) << (8 * (mode >> 1));
        } else if (mode < 12) {
            w = 16;
            v = u64(imm) << (8 * ((mode >> 1) & 1));
        } else if (mode < 14) {
            w = 32;
            unsigned s = 8 << unsigned(mode - 12);
            v = (u64(imm) << s) | mask(s);
        } else if (mode == 14) {
            if (u) {
                w = 64;
                v = 0;
                for (unsigned bit = 0; bit < 8; bit++)
                    if (imm & (1u << bit))
                        v |= 255ULL << (bit * 8);
            } else {
                w = 8;
                v = imm;
            }
        } else {
            w = u ? 64 : 32;
            auto f = expandFloat(imm);
            v = u ? std::bit_cast<u64>(f) : std::bit_cast<u32>(float(f));
        }
        if (u && mode < 14)
            v = ~v;
        for (unsigned j = 0; j < width / w; j++) {
            auto old = lane(dest, j, w);
            put(j, w, mode < 12 && (mode & 1) ? (u ? old & v : old | v) : v);
        }
    } else if ((i & 0x7fbffc00) == 0x1e270000) {
        out.lo = (i >> 31) ? get(n) : u32(get(n));
    } else if ((i & 0x7fbffc00) == 0x1e260000) {
        set(d, a.lo, i >> 31);
        return;
    } else if ((i & 0xfffffc00) == 0x9eaf0000) {
        out = {dest.lo, get(n)};
    } else if ((i & 0xfffffc00) == 0x9eae0000) {
        set(d, a.hi);
        return;
    } else if ((i & 0xffbffc00) == 0x1e204000) {
        out.lo = (i & (1 << 22)) ? a.lo : u32(a.lo);
    } else if ((i & 0x8f3ffc00) == 0x0e209800 || (i & 0x8f3ffc00) == 0x0e208800 ||
               (i & 0xaf3ffc00) == 0x0e20a800) {
        // Signed integer comparisons against zero. The scalar encoding uses
        // Dn only, even though the Q bit is set, and clears the high half.
        const bool scalar = i & (1 << 28);
        if ((scalar && (!q || bits != 64)) || (!q && bits == 64))
            unsupported("SIMD compare width");
        for (unsigned j = 0; j < (scalar ? 1 : width / bits); j++) {
            i64 v = sign(lane(a, j, bits), bits);
            bool yes = (i & 0x2000) ? v < 0
                       : (i & 0x1000) ? (u ? v <= 0 : v == 0)
                                      : (u ? v >= 0 : v > 0);
            put(j, bits, yes ? ~0ULL : 0);
        }
    } else if ((i & 0xbf3ffc00) == 0x0e205800) {
        for (unsigned j = 0; j < width / 8; j++)
            put(j, 8, std::popcount(lane(a, j, 8)));
    } else if ((i & 0x5f800000) == 0x1e000000 || (i & 0xff800000) == 0x1f000000) {
        bool dbl = i & (1 << 22), sf = i >> 31;
        auto fp = [&](u64 value) -> double {
            return dbl ? std::bit_cast<double>(value) : double(std::bit_cast<float>(u32(value)));
        };
        auto raw = [&](double v) {
            return dbl ? std::bit_cast<u64>(v) : u64(std::bit_cast<u32>(float(v)));
        };
        auto integral = [](double value, unsigned mode) {
            switch (mode) {
                case 1:
                    return std::ceil(value);
                case 2:
                    return std::floor(value);
                case 3:
                    return std::trunc(value);
                case 4:
                    return std::round(value);
                default: {
                    // Nearest, ties to even, independent of host rounding.
                    double v = std::round(value);
                    if (std::abs(v - value) == 0.5 && std::fmod(v, 2.0) != 0)
                        return std::trunc(value);
                    return v;
                }
            }
        };
        double left = fp(a.lo), right = fp(b.lo);
        u32 op = i & 0xffbffc00;
        if ((i & 0x7fbefc00) == 0x1e220000) {
            u64 x = sf ? get(n) : u32(get(n));
            out.lo = raw((i & 65536) ? double(x) : double(sign(x, sf ? 64 : 32)));
        } else if ((i & 0x7fa6fc00) == 0x1e200000 || (i & 0x7fbefc00) == 0x1e240000) {
            bool uns = i & 65536;
            unsigned width = sf ? 64 : 32;
            unsigned mode = (i & (1 << 18)) ? 4 : (i >> 19) & 3;
            set(d, toInteger(integral(left, mode), width, uns), sf);
            return;
        } else if ((i & 0xffa00c00) == 0x1e200800) {
            switch ((i >> 12) & 15) {
                case 0:
                    out.lo = raw(left * right);
                    break;
                case 1:
                    out.lo = raw(left / right);
                    break;
                case 2:
                    out.lo = raw(left + right);
                    break;
                case 3:
                    out.lo = raw(left - right);
                    break;
                case 4:
                case 6:
                    out.lo = raw(std::fmax(left, right));
                    break;
                case 5:
                case 7:
                    out.lo = raw(std::fmin(left, right));
                    break;
                case 8:
                    out.lo = raw(-left * right);
                    break;
                default:
                    unsupported("FP arithmetic");
            }
        } else if ((i & 0xffa0fc07) == 0x1e202000) {
            if (i & 8)
                right = 0;
            ps = (ps & ~NZCV) | (left == right ? Z | C : left < right ? N : left > right ? C : C | V);
            return;
        } else if ((i & 0xffa00c00) == 0x1e200c00) {
            out.lo = raw(cond((i >> 12) & 15) ? left : right);
        } else if ((i & 0xffa01fe0) == 0x1e201000) {
            unsigned imm = (i >> 13) & 255;
            out.lo = raw(expandFloat(imm));
        } else if ((i & 0xff800000) == 0x1f000000) {
            double z = fp(vec[(i >> 10) & 31].lo);
            bool minus = i & (1 << 15), neg = i & (1 << 21);
            if (minus != neg)
                left = -left;
            if (neg)
                z = -z;
            out.lo = raw(dbl ? std::fma(left, right, z) : std::fma(float(left), float(right), float(z)));
        } else if (op == 0x1e20c000)
            out.lo = raw(std::abs(left));
        else if (op == 0x1e214000)
            out.lo = raw(-left);
        else if (op == 0x1e21c000)
            out.lo = raw(std::sqrt(left));
        else if (op >= 0x1e244000 && op <= 0x1e27c000 && (op & 0x7c00) == 0x4000) {
            unsigned mode = (op >> 15) & 7;
            if (mode == 5)
                unsupported("FP rounding");
            double value = integral(left, mode >= 6 ? (fpcr >> 22) & 3 : mode);
            if (mode == 6 && std::isfinite(left) && left != value)
                fpsr |= 16;
            out.lo = raw(value);
        } else if (op == 0x1e22c000)
            out.lo = std::bit_cast<u64>(left);
        else if (op == 0x1e224000)
            out.lo = std::bit_cast<u32>(float(left));
        else
            unsupported("FP conversion");
    } else if ((i & 0xbfe08c00) == 0x0e000000) {
        unsigned bytes = 16 * (((i >> 13) & 3) + 1);
        for (unsigned j = 0; j < width / 8; j++) {
            unsigned idx = unsigned(lane(b, j, 8));
            u64 v = idx < bytes  ? lane(vec[(n + idx / 16) & 31], idx % 16, 8)
                    : (i & 4096) ? lane(dest, j, 8)
                                 : 0;
            put(j, 8, v);
        }
    } else if ((i & 0xbf208c00) == 0x0e000800) {
        unsigned kind = (i >> 12) & 3, count = width / bits;
        unsigned half = (i >> 14) & 1;
        for (unsigned j = 0; j < count; j++) {
            if (kind == 1)
                put(j, bits, lane(j < count / 2 ? a : b, (2 * j) % count + half, bits));
            else if (kind == 2)
                put(j, bits, lane(j & 1 ? b : a, (j & ~1) + half, bits));
            else if (kind == 3)
                put(j, bits, lane(j & 1 ? b : a, j / 2 + half * (count / 2), bits));
            else
                unsupported("SIMD permute");
        }
    } else
        unsupported("SIMD");
    vec[d] = out;
}
} // namespace layer

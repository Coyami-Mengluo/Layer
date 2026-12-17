#include "arm64.h"
#include "vm.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace layer {
namespace {
// Saturation is sticky across all lanes and instructions until MSR FPSR.
constexpr u32 QC = 1u << 27;

template<class F> F quietNaN(F x) {
    using B = std::conditional_t<sizeof(F)==4,u32,u64>;
    constexpr B quiet = B(1) << (std::numeric_limits<F>::digits - 2);
    return std::bit_cast<F>(std::bit_cast<B>(x) | quiet);
}

// A host operation such as zero times infinity can produce a negative
// NaN. ARM uses the default quiet NaN for invalid operations, and otherwise
// propagates the operand payload (addend first for fused multiply-add).
template<class F> F fpResult(F value, F x, F y) {
    if (!std::isnan(value)) return value;
    if (std::isnan(x)) return quietNaN(x);
    if (std::isnan(y)) return quietNaN(y);
    return std::numeric_limits<F>::quiet_NaN();
}

template<class F> F fused(F x, F y, F add) {
    F result = std::fma(x,y,add);
    if (!std::isnan(result)) return result;
    if ((std::isinf(x) && y == 0) || (std::isinf(y) && x == 0))
        return std::numeric_limits<F>::quiet_NaN();
    if (std::isnan(add)) return quietNaN(add);
    return fpResult(result,x,y);
}

template<class F> F fpExtremum(F a, F b, bool minimum, bool numeric) {
    if (std::isnan(a)) return numeric && !std::isnan(b) ? b : quietNaN(a);
    if (std::isnan(b)) return numeric ? a : quietNaN(b);
    if (a == b) return std::signbit(a) == minimum ? a : b;
    return (a < b) == minimum ? a : b;
}

// Estimate a reciprocal on the architecture's quantized mantissa grid.
// Keep exponent scaling separate, including for subnormal inputs.
unsigned estimateMantissa(unsigned bin, bool root) {
    if (!root) return ((1u << 19) / (2 * bin + 1) + 1) / 2;
    unsigned midpoint = bin < 256 ? 2 * bin + 1 : 2 * (bin | 1);
    return (unsigned(std::sqrt(double((1u << 28) - 1) / midpoint)) + 1) / 2;
}

template<class F> F estimate(F x, bool root, u32& fpsr) {
    if (std::isnan(x)) return quietNaN(x);
    if (x == 0) {
        fpsr |= 2;
        return std::copysign(std::numeric_limits<F>::infinity(),x);
    }
    if (root && x < 0) {
        fpsr |= 1;
        return std::numeric_limits<F>::quiet_NaN();
    }
    if (std::isinf(x)) return std::copysign(F(0),x);
    int power;
    F mantissa = std::frexp(std::abs(x), &power);
    if (root && power % 2) {
        ++power;
        mantissa *= F(0.5);
    }
    unsigned e = estimateMantissa(unsigned(mantissa * 512),root);
    return std::copysign(std::ldexp(F(e),-8-(root ? power/2 : power)),x);
}

// Convert directly from binary64 to avoid double rounding at half-way
// points. All binary32 values are exactly representable in binary64.
u16 narrowHalf(double x, u32 fpcr, u32& fpsr) {
    const u64 raw = std::bit_cast<u64>(x);
    const u16 sign = u16(raw >> 48) & 0x8000;
    const u64 fraction = raw & ((1ULL << 52) - 1);
    const int exponent = int((raw >> 52) & 2047) - 1023;
    if (exponent == 1024) {
        if (!fraction) return sign | 0x7c00;
        if (!(fraction & (1ULL << 51))) fpsr |= 1;
        return fpcr & (1u << 25) ? 0x7e00 : u16(sign | 0x7e00 | (fraction >> 42));
    }
    if (!fraction && exponent == -1023) return sign;
    const unsigned mode = (fpcr >> 22) & 3;
    const bool away = (mode == 1 && !sign) || (mode == 2 && sign);
    const unsigned shift = 42 + unsigned(std::max(0, -14 - exponent));
    const u64 mantissa = fraction | (1ULL << 52);
    unsigned h = exponent > 15 ? 0x7c00 : unsigned(std::max(0, exponent + 14)) * 1024;
    if (shift < 64) h += unsigned(mantissa >> shift);
    const u64 tail = shift >= 64 ? mantissa : mantissa & ((1ULL << shift) - 1);
    if (tail) {
        const u64 mid = shift >= 64 ? UINT64_MAX : 1ULL << (shift - 1);
        if (away || (!mode && (tail > mid || (tail == mid && (h & 1))))) ++h;
        fpsr |= 16;
        if (exponent < -14) fpsr |= 8;
    }
    if (h >= 0x7c00) {
        fpsr |= 4 | 16;
        h = !mode || away ? 0x7c00 : 0x7bff;
    }
    return sign | u16(h);
}

float widenHalf(u16 h, u32 fpcr, u32& fpsr) {
    const unsigned exp = (h >> 10) & 31, frac = h & 1023;
    const u32 sign = u32(h & 0x8000) << 16;
    if (!exp) {
        float x = std::ldexp(float(frac), -24);
        return sign ? -x : x;
    }
    if (exp != 31) return std::bit_cast<float>(sign | ((exp + 112) << 23) | (frac << 13));
    if (frac && !(frac & 512)) fpsr |= 1;
    if (frac && (fpcr & (1u << 25))) return std::numeric_limits<float>::quiet_NaN();
    return std::bit_cast<float>(sign | (frac ? 0x7fc00000 : 0x7f800000) | (frac << 13));
}
} // namespace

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
    auto toInteger = [&](double x, unsigned w, bool uns) -> u64 {
        const double integral = std::trunc(x);
        double hi = std::ldexp(1.0, int(w - !uns));
        if (!(integral < hi && integral >= (uns ? 0 : -hi))) {
            fpsr |= 1;
            if (std::isnan(x)) return 0;
            if (x >= hi) return mask(w - !uns);
            return uns ? 0 : 1ULL << (w - 1);
        }
        if (x != integral) fpsr |= 16;
        return uns ? u64(integral) : u64(i64(integral));
    };
    auto satS = [&](__int128 v, unsigned w) {
        const __int128 limit = __int128(1) << (w - 1);
        const __int128 clipped = std::clamp(v, -limit, limit - 1);
        if (v != clipped) fpsr |= QC;
        return u64(clipped) & mask(w);
    };
    auto satU = [&](__int128 v, unsigned w) {
        const __int128 clipped = std::clamp<__int128>(v, 0, mask(w));
        if (v != clipped) fpsr |= QC;
        return u64(clipped);
    };
    auto mulHigh = [&](u64 x, u64 y, unsigned w, bool round) {
        __int128 v = __int128(2) * sign(x,w) * sign(y,w);
        if (round) v += __int128(1) << (w - 1);
        return satS(v >> w, w);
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
    } else if (((i & 0x9f800400) == 0x0f000400 || (i & 0xdf800400) == 0x5f000400) &&
               (i & 0x00780000)) {
        unsigned imm = (i >> 16) & 127, w = 1u << (31 - std::countl_zero(imm));
        unsigned k = (i >> 11) & 31;
        bool isScalar = (i & (1 << 28)) != 0;
        if ((!q && w == 64) || (isScalar && w != 64 && k < 12) ||
            (isScalar && (k == 20 || (!u && (k == 16 || k == 17)))))
            unsupported("SIMD shift width");
        if (k == 20 && w <= 32) {
            for (unsigned j = 0; j < 64 / w; j++) {
                auto v = lane(a, j + (q ? 64 / w : 0), w);
                put(j, 2 * w, (u ? v : u64(sign(v, w))) << (imm - w));
            }
            vec[d] = out;
            return;
        }
        if ((k == 16 || k == 17 || k == 18 || k == 19) && w <= 32) {
            // SHRN(16,!u), RSHRN(17,!u), SQSHRUN(16,u), SQRSHRUN(17,u),
            // SQSHRN(18,!u), UQSHRN(18,u), SQRSHRN(19,!u), UQRSHRN(19,u)
            bool round = (k == 17 || k == 19);
            bool sat = (k >= 18) || u;
            unsigned shift = 2 * w - imm;
            if (!isScalar && q)
                out = dest;
            unsigned count = isScalar ? 1 : (64 / w);
            unsigned part = (!isScalar && q) ? count : 0;
            for (unsigned j = 0; j < count; j++) {
                u64 rawv = lane(a, j, 2 * w);
                bool srcSigned = (k == 16 || k == 17) ? true : !u;
                __int128 sv = srcSigned ? __int128(sign(rawv, 2 * w)) : __int128(rawv);
                if (round) sv += (__int128(1) << (shift - 1));
                sv >>= shift;
                u64 res = !sat ? (u64(sv) & mask(w))
                        : ((k == 16 || k == 17) || u) ? satU(sv, w) : satS(sv, w);
                put(part + j, w, res);
            }
            vec[d] = out;
            return;
        }
        for (unsigned j = 0; j < (isScalar ? 1 : width / w); j++) {
            u64 v = lane(a, j, w), o = lane(dest, j, w);
            if (k == 0 || k == 2 || k == 4 || k == 6) {
                // SSHR/USHR(0), SSRA/USRA(2), SRSHR/URSHR(4), SRSRA/URSRA(6)
                unsigned shift = 2 * w - imm;
                bool round = (k == 4 || k == 6);
                bool acc = (k == 2 || k == 6);
                __int128 sv = u ? __int128(v) : __int128(sign(v, w));
                if (round) sv += (__int128(1) << (shift - 1));
                v = u64(sv >> shift);
                if (acc) v += o;
            } else if (k == 10) {
                v <<= (imm - w);
                if (u)
                    v |= o & mask(imm - w);
            } else if (k == 8 && u) {
                unsigned shift = 2 * w - imm;
                v = (shift == 64 ? 0 : v >> shift) | (o & ~mask(w - shift));
            } else if (k == 12 && u) {
                // SQSHLU
                v = satU(__int128(sign(v, w)) << (imm - w), w);
            } else if (k == 14) {
                // SQSHL (!u) / UQSHL (u)
                __int128 sv = u ? (__int128(v) << (imm - w)) : (__int128(sign(v, w)) << (imm - w));
                v = u ? satU(sv, w) : satS(sv, w);
            } else if (k == 28 && (w == 32 || w == 64)) {
                // SCVTF (!u) / UCVTF (u) fixed-point
                int fbits = int(2 * w - imm);
                double x = u ? double(v) : double(sign(v, w));
                double r = std::ldexp(x, -fbits);
                v = w == 32 ? std::bit_cast<u32>(float(r)) : std::bit_cast<u64>(r);
            } else if (k == 31 && (w == 32 || w == 64)) {
                // FCVTZS (!u) / FCVTZU (u) fixed-point
                int fbits = int(2 * w - imm);
                double x = w == 32 ? double(std::bit_cast<float>(u32(v))) : std::bit_cast<double>(v);
                double scaled = std::ldexp(x, fbits);
                v = toInteger(scaled, w, u);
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
               (i & 0xdf20fc00) == 0x5e20e400 || (i & 0xff20fc00) == 0x5e20fc00 ||
               (i & 0x8fbffc00) == 0x0e21d800 ||
               (i & 0x8fbffc00) == 0x0ea1b800 || (i & 0xffbffc00) == 0x7e30d800) {
        bool dbl = i & 0x400000, scalar = i & 0x10000000;
        if ((dbl || scalar) && !q)
            unsupported("SIMD FP width");
        unsigned w = dbl ? 64 : 32, count = width / w;
        u32 kind = i & 0xafa0fc00;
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
                else if ((i & 0xffbffc00) == 0x7e30d800)
                    result = fpResult(elem(a,0) + elem(a,1),elem(a,0),elem(a,1));
                else
                    switch (kind) {
                        case 0x2e20dc00:
                            result = fpResult(x * y,x,y);
                            break;
                        case 0x2e20fc00:
                            result = fpResult(x / y,x,y);
                            break;
                        case 0x0e20fc00: // FRECPS
                        case 0x0ea0fc00: { // FRSQRTS
                            bool root = kind == 0x0ea0fc00;
                            if ((std::isinf(x) && y == 0) || (std::isinf(y) && x == 0))
                                result = root ? F(1.5) : F(2);
                            else if (root)
                                result = fused(-x,y,F(3)) * F(0.5);
                            else
                                result = fused(-x,y,F(2));
                            break;
                        }
                        case 0x0e20d400:
                            result = fpResult(x + y,x,y);
                            break;
                        case 0x0ea0d400:
                            result = fpResult(x - y,x,y);
                            break;
                        case 0x0e20f400:
                        case 0x0e20c400:
                        case 0x0ea0f400:
                        case 0x0ea0c400:
                            result = fpExtremum(x,y,kind & 0x800000,!(kind & 0x3000));
                            break;
                        case 0x0e20cc00:
                            result = fused(x, y, elem(dest, j));
                            break;
                        case 0x0ea0cc00:
                            result = fused(-x, y, elem(dest, j));
                            break;
                        case 0x2e20d400: {
                            const auto& src = j < count / 2 ? a : b;
                            unsigned k = (2 * j) % count;
                            x = elem(src,k);
                            y = elem(src,k+1);
                            result = fpResult(x + y,x,y);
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
    } else if ((i & 0x9f200400) == 0x0e200400 || (i & 0xdf20dc00) == 0x5e200c00 ||
               (i & 0xdf20fc00) == 0x5e20b400 || (i & 0xdfe0f400) == 0x5ee08400 ||
               (i & 0xdfe0f400) == 0x5ee03400 || (i & 0xdfe0fc00) == 0x5ee04400) {
        for (unsigned j = 0; j < (i & (1 << 28) ? 1 : width / bits); j++) {
            u64 x = lane(a, j, bits), y = lane(b, j, bits), z;
            switch (tag & 0xfc00) {
                case 0x0400: // SHADD / UHADD
                case 0x1400: // SRHADD / URHADD
                case 0x2400: // SHSUB / UHSUB
                case 0x0c00: // SQADD / UQADD
                case 0x2c00: { // SQSUB / UQSUB
                    bool saturating = i & 0x800;
                    if (!saturating && bits == 64) unsupported("SIMD halving width");
                    __int128 lhs = u ? __int128(x) : sign(x,bits);
                    __int128 rhs = u ? __int128(y) : sign(y,bits);
                    __int128 value = i & 0x2000 ? lhs - rhs : lhs + rhs;
                    if (saturating)
                        z = u ? satU(value,bits) : satS(value,bits);
                    else
                        z = u64((value + ((i >> 12) & 1)) >> 1);
                    break;
                }
                case 0xb400: // SQDMULH / SQRDMULH
                    if (bits != 16 && bits != 32) unsupported("SIMD multiply width");
                    z = mulHigh(x,y,bits,u);
                    break;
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
    } else if ((i & 0x9f3ffc00) == 0x0e20b800 || (i & 0xdf3ffc00) == 0x5e20b800) {
        const bool scalar = (i & (1u << 28)) != 0;
        for (unsigned j = 0; j < (scalar ? 1 : width / bits); j++) {
            i64 v = sign(lane(a, j, bits), bits);
            u64 res = u || v < 0 ? 0 - u64(v) : u64(v);
            put(j, bits, res);
        }
    } else if ((i & 0xbf3ffc00) == 0x0e205800) {
        for (unsigned j = 0; j < width / 8; j++)
            put(j, 8, std::popcount(lane(a, j, 8)));
    } else if ((i & 0xffff7c00) == 0x1ee24000) {
        // H -> S/D uses type 11, outside the single/double decoder below.
        float x = widenHalf(u16(a.lo),fpcr,fpsr);
        out.lo = i & 0x8000 ? std::bit_cast<u64>(double(x)) : std::bit_cast<u32>(x);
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
        if ((i & 0x7fbe0000) == 0x1e180000 || (i & 0x7fbe0000) == 0x1e020000) {
            // Fixed-point scalar conversion to/from a general register.
            const int fbits = 64 - int((i >> 10) & 63);
            const bool uns = i & 65536;
            if (!sf && fbits > 32) unsupported("FP fixed-point scale");
            if (i & (1u << 20)) {
                set(d, toInteger(std::ldexp(left,fbits),sf ? 64 : 32,uns),sf);
                return;
            }
            const u64 v = sf ? get(n) : u32(get(n));
            if (dbl)
                out.lo = raw(std::ldexp(uns ? double(v) : double(sign(v,sf ? 64 : 32)), -fbits));
            else
                out.lo = raw(std::ldexp(uns ? float(v) : float(sign(v,sf ? 64 : 32)), -fbits));
        } else if ((i & 0x7fbefc00) == 0x1e220000) {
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
                    out.lo = raw(fpResult(left * right,left,right));
                    break;
                case 1:
                    out.lo = raw(fpResult(left / right,left,right));
                    break;
                case 2:
                    out.lo = raw(fpResult(left + right,left,right));
                    break;
                case 3:
                    out.lo = raw(fpResult(left - right,left,right));
                    break;
                case 4:
                case 6:
                    out.lo = raw(fpExtremum(left,right,false,i & 0x2000));
                    break;
                case 5:
                case 7:
                    out.lo = raw(fpExtremum(left,right,true,i & 0x2000));
                    break;
                case 8:
                    out.lo = raw(-fpResult(left * right,left,right));
                    break;
                default:
                    unsupported("FP arithmetic");
            }
        } else if ((i & 0xffa0fc07) == 0x1e202000) {
            if (i & 8)
                right = 0;
            ps = (ps & ~NZCV) | (left == right ? Z | C : left < right ? N : left > right ? C : C | V);
            return;
        } else if ((i & 0xffa00c00) == 0x1e200400) {
            // FCCMP / FCCMPE
            if (cond((i >> 12) & 15))
                ps = (ps & ~NZCV) | (left == right ? Z | C : left < right ? N : left > right ? C : C | V);
            else
                ps = (ps & ~NZCV) | (u64(i & 15) << 28);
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
            out.lo = raw(dbl ? fused(left, right, z) : fused(float(left), float(right), float(z)));
        } else if (op == 0x1e20c000)
            out.lo = raw(std::abs(left));
        else if (op == 0x1e214000)
            out.lo = raw(-left);
        else if (op == 0x1e21c000)
            out.lo = raw(left < 0 ? std::numeric_limits<double>::quiet_NaN() : std::sqrt(left));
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
        else if (op == 0x1e23c000)
            out.lo = narrowHalf(left, fpcr, fpsr);
        else
            unsupported("FP conversion");
    } else if ((i & 0x9f200c00) == 0x0e200000) {
        // Advanced SIMD three different: S/UADDL, S/UADDW, S/USUBL, S/USUBW,
        // ADDHN, SUBHN, S/UABAL, S/UABDL, S/UMLAL, S/UMLSL, S/UMULL, PMULL (and *2 when Q=1).
        unsigned op = (i >> 12) & 15;
        if (op == 14 && !u && bits == 64) {
            u64 x = q ? a.hi : a.lo, y = q ? b.hi : b.lo;
            u64 lo = 0, hi = 0;
            for (unsigned bit = 0; bit < 64; ++bit) {
                if ((y >> bit) & 1) {
                    lo ^= x << bit;
                    if (bit) hi ^= x >> (64 - bit);
                }
            }
            out.lo = lo;
            out.hi = hi;
        } else if (bits < 64) {
            unsigned wide = bits * 2, count = 64 / bits, part = q ? count : 0;
            auto ext = [&](u64 v) -> u64 { return u ? v : u64(sign(v, bits)); };
            if (op == 4 || op == 6) {
                // ADDHN{2} / RADDHN{2} (op==4), SUBHN{2} / RSUBHN{2} (op==6)
                out = q ? dest : Vec{};
                u64 round = u ? (1ULL << (bits - 1)) : 0;
                for (unsigned j = 0; j < count; j++) {
                    u64 wa = lane(a, j, wide), wb = lane(b, j, wide);
                    u64 r = (op == 4 ? wa + wb : wa - wb) + round;
                    put(part + j, bits, r >> bits);
                }
            } else {
                for (unsigned j = 0; j < count; j++) {
                    u64 ea = ext(lane(a, part + j, bits)), eb = ext(lane(b, part + j, bits));
                    u64 wa = lane(a, j, wide), wd = lane(dest, j, wide);
                    u64 r = 0;
                    switch (op) {
                        case 0: r = ea + eb; break;
                        case 1: r = wa + eb; break;
                        case 2: r = ea - eb; break;
                        case 3: r = wa - eb; break;
                        case 5: {
                            u64 diff = u ? (ea >= eb ? ea - eb : eb - ea)
                                         : u64(i64(ea) >= i64(eb) ? i64(ea) - i64(eb) : i64(eb) - i64(ea));
                            r = wd + diff;
                            break;
                        }
                        case 7:
                            r = u ? (ea >= eb ? ea - eb : eb - ea)
                                  : u64(i64(ea) >= i64(eb) ? i64(ea) - i64(eb) : i64(eb) - i64(ea));
                            break;
                        case 8: r = wd + ea * eb; break;
                        case 10: r = wd - ea * eb; break;
                        case 12: r = ea * eb; break;
                        case 14: {
                            u64 x = lane(a, part + j, bits), y = lane(b, part + j, bits);
                            for (unsigned bit = 0; bit < bits; ++bit)
                                if ((y >> bit) & 1) r ^= x << bit;
                            break;
                        }
                        default: unsupported("SIMD three different");
                    }
                    put(j, wide, r);
                }
            }
        } else {
            unsupported("SIMD three different");
        }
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
    } else if ((i & 0x9f000400) == 0x0f000000 || (i & 0xdf000400) == 0x5f000000) {
        // Advanced SIMD vector/scalar x indexed element:
        // FMUL, FMLA, FMLS, FMULX, MUL, MLA, MLS, S/UMULL, S/UMLAL, S/UMLSL,
        // SQDMULH, SQRDMULH, SQDMULL, SQDMLAL, SQDMLSL.
        bool isScalar = (i & 0x50000000) == 0x50000000;
        unsigned sz = (i >> 22) & 3;
        unsigned op = (i >> 12) & 15;
        unsigned L = (i >> 21) & 1, M = (i >> 20) & 1, H = (i >> 11) & 1;
        bool isFp = (op == 1 || op == 5 || op == 9);
        if (isFp) {
            if (sz < 2) unsupported("SIMD element FP size");
            unsigned ebits = sz == 2 ? 32 : 64;
            unsigned idx = sz == 2 ? ((H << 1) | L) : H;
            unsigned rm = (M << 4) | ((i >> 16) & 15);
            unsigned count = isScalar ? 1 : (width / ebits);
            auto evalFp = [&](u64 va, u64 ve, u64 vd) -> u64 {
                if (ebits == 32) {
                    float fa = std::bit_cast<float>(u32(va)), fe = std::bit_cast<float>(u32(ve)), fd = std::bit_cast<float>(u32(vd));
                    float res = 0.0f;
                    if (op == 9 && !u) res = fpResult(fa * fe,fa,fe);
                    else if (op == 9 && u) res = (std::isinf(fa) && fe == 0.0f) || (fa == 0.0f && std::isinf(fe))
                        ? (std::signbit(fa) != std::signbit(fe) ? -2.0f : 2.0f) : fa * fe;
                    else if (op == 1 && !u) res = fused(fa, fe, fd);
                    else if (op == 5 && !u) res = fused(-fa, fe, fd);
                    else unsupported("SIMD element FP op");
                    return std::bit_cast<u32>(res);
                } else {
                    double da = std::bit_cast<double>(va), de = std::bit_cast<double>(ve), dd = std::bit_cast<double>(vd);
                    double res = 0.0;
                    if (op == 9 && !u) res = fpResult(da * de,da,de);
                    else if (op == 9 && u) res = (std::isinf(da) && de == 0.0) || (da == 0.0 && std::isinf(de))
                        ? (std::signbit(da) != std::signbit(de) ? -2.0 : 2.0) : da * de;
                    else if (op == 1 && !u) res = fused(da, de, dd);
                    else if (op == 5 && !u) res = fused(-da, de, dd);
                    else unsupported("SIMD element FP op");
                    return std::bit_cast<u64>(res);
                }
            };
            u64 ve = lane(vec[rm], idx, ebits);
            for (unsigned j = 0; j < count; ++j)
                put(j, ebits, evalFp(lane(a, j, ebits), ve, lane(dest, j, ebits)));
        } else {
            if (sz != 1 && sz != 2) unsupported("SIMD element int size");
            unsigned ebits = sz == 1 ? 16 : 32;
            unsigned idx = sz == 1 ? ((H << 2) | (L << 1) | M) : ((H << 1) | L);
            unsigned rm = sz == 1 ? ((i >> 16) & 15) : ((M << 4) | ((i >> 16) & 15));
            u64 ve = lane(vec[rm], idx, ebits);
            bool isLong = (op == 2 || op == 3 || op == 6 || op == 7 || op == 10 || op == 11);
            if (!isLong) {
                unsigned count = isScalar ? 1 : (width / ebits);
                for (unsigned j = 0; j < count; ++j) {
                    u64 va = lane(a, j, ebits), vd = lane(dest, j, ebits), res = 0;
                    if (op == 8 && !u) res = va * ve;
                    else if (op == 0 && u) res = vd + va * ve;
                    else if (op == 4 && u) res = vd - va * ve;
                    else if ((op == 12 || op == 13) && !u)
                        res = mulHigh(va,ve,ebits,op == 13);
                    else unsupported("SIMD element int op");
                    put(j, ebits, res);
                }
            } else {
                unsigned wide = ebits * 2;
                unsigned count = isScalar ? 1 : (64 / ebits);
                unsigned part = (!isScalar && q) ? count : 0;
                for (unsigned j = 0; j < count; ++j) {
                    u64 va = lane(a, part + j, ebits), vd = lane(dest, j, wide), res = 0;
                    if (op == 10) res = u ? (va * ve) : u64(sign(va, ebits) * sign(ve, ebits));
                    else if (op == 2) res = vd + (u ? (va * ve) : u64(sign(va, ebits) * sign(ve, ebits)));
                    else if (op == 6) res = vd - (u ? (va * ve) : u64(sign(va, ebits) * sign(ve, ebits)));
                    else if (op == 11 && !u) res = satS(__int128(2) * sign(va, ebits) * sign(ve, ebits), wide);
                    else if (op == 3 && !u) res = satS(__int128(sign(vd, wide)) + __int128(2) * sign(va, ebits) * sign(ve, ebits), wide);
                    else if (op == 7 && !u) res = satS(__int128(sign(vd, wide)) - __int128(2) * sign(va, ebits) * sign(ve, ebits), wide);
                    else unsupported("SIMD element long op");
                    put(j, wide, res);
                }
            }
        }
    } else if ((i & 0x9f3e0c00) == 0x0e300800) {
        // Advanced SIMD across lanes: S/UADDLV, ADDV, S/UMAXV, S/UMINV, FMAXV, FMINV, FMAXNMV, FMINNMV
        unsigned op = (i >> 12) & 31, sz = (i >> 22) & 3;
        if (op == 0x03 && bits <= 32) {
            // SADDLV (u=0) / UADDLV (u=1)
            u64 sum = 0;
            for (unsigned j = 0; j < width / bits; ++j)
                sum += u ? lane(a, j, bits) : u64(sign(lane(a, j, bits), bits));
            put(0, bits * 2, sum);
        } else if (op == 0x1b && !u && bits <= 32) {
            // ADDV
            u64 sum = 0;
            for (unsigned j = 0; j < width / bits; ++j)
                sum += lane(a, j, bits);
            put(0, bits, sum);
        } else if ((op == 0x0a || op == 0x1a) && bits <= 32) {
            // S/UMAXV (op=0x0a), S/UMINV (op=0x1a)
            u64 best = lane(a, 0, bits);
            for (unsigned j = 1; j < width / bits; ++j) {
                u64 v = lane(a, j, bits);
                bool better = u ? (op == 0x0a ? v > best : v < best)
                                : (op == 0x0a ? sign(v, bits) > sign(best, bits) : sign(v, bits) < sign(best, bits));
                if (better) best = v;
            }
            put(0, bits, best);
        } else if ((op == 0x0c || op == 0x0f) && u && q && !(sz & 1)) {
            // FMAX(NM)V/FMIN(NM)V reduce four single-precision elements.
            auto f = [&](unsigned j) { return std::bit_cast<float>(u32(lane(a,j,32))); };
            auto pair = [&](float x, float y) { return fpExtremum(x,y,sz & 2,op == 0x0c); };
            put(0,32,std::bit_cast<u32>(pair(pair(f(0),f(1)),pair(f(2),f(3)))));
        } else {
            unsupported("SIMD across lanes");
        }
    } else if ((i & 0xdf3e0c00) == 0x5e300800) {
        // Advanced SIMD scalar pairwise: ADDP, FADDP, FMAXNMP, FMINNMP, FMAXP, FMINP
        unsigned op = (i >> 12) & 31, sz = (i >> 22) & 3;
        if (op == 0x1b && !u && sz == 3) {
            out.lo = a.lo + a.hi;
        } else if (u && (op == 0x0d || op == 0x0c || op == 0x0f)) {
            auto pair = [&]<typename B, typename F>(F) {
                F x = std::bit_cast<F>(B(lane(a,0,sizeof(B)*8)));
                F y = std::bit_cast<F>(B(lane(a,1,sizeof(B)*8)));
                return std::bit_cast<B>(op == 0x0d ? x + y : fpExtremum(x,y,sz & 2,op == 0x0c));
            };
            out.lo = sz & 1 ? pair.template operator()<u64>(double{}) : pair.template operator()<u32>(float{});
        } else {
            unsupported("SIMD scalar pairwise");
        }
    } else if ((i & 0x9f3e0c00) == 0x0e200800 || (i & 0xdf3e0c00) == 0x5e200800) {
        // Advanced SIMD two-register miscellaneous (remaining ops):
        // SHLL/SHLL2, XTN/SQXTN/UQXTN/SQXTUN, S/UADDLP, S/UADALP, CLS/CLZ/CNT/RBIT,
        // SUQADD/USQADD/SQABS/SQNEG, FRECPE/FRSQRTE/URECPE/URSQRTE, FCVTN/FCVTL.
        bool isScalar = (i & 0x50000000) == 0x50000000;
        unsigned op = (i >> 12) & 31;
        unsigned sz = (i >> 22) & 3;
        if (op == 0x13 && u && !isScalar && bits <= 32) {
            // SHLL / SHLL2
            unsigned wide = bits * 2, count = 64 / bits, part = q ? count : 0;
            for (unsigned j = 0; j < count; ++j)
                put(j, wide, lane(a, part + j, bits) << bits);
        } else if ((op == 0x12 || op == 0x14) && bits <= 32) {
            // XTN/SQXTUN (op=0x12), SQXTN/UQXTN (op=0x14)
            unsigned wide = bits * 2;
            unsigned count = isScalar ? 1 : (64 / bits);
            unsigned part = (!isScalar && q) ? count : 0;
            if (!isScalar && q) out = dest;
            for (unsigned j = 0; j < count; ++j) {
                u64 v = lane(a, j, wide);
                u64 r = 0;
                if (op == 0x12 && !u) r = v & mask(bits);
                else if (op == 0x12 && u) r = satU(sign(v, wide), bits);
                else if (op == 0x14 && !u) r = satS(sign(v, wide), bits);
                else r = satU(v, bits);
                put(part + j, bits, r);
            }
        } else if ((op == 0x02 || op == 0x06) && !isScalar && bits <= 32) {
            // S/UADDLP (op=0x02), S/UADALP (op=0x06)
            unsigned wide = bits * 2, count = width / wide;
            for (unsigned j = 0; j < count; ++j) {
                u64 x = lane(a, 2 * j, bits), y = lane(a, 2 * j + 1, bits);
                u64 sum = u ? (x + y) : u64(sign(x, bits) + sign(y, bits));
                if (op == 0x06) sum += lane(dest, j, wide);
                put(j, wide, sum);
            }
        } else if (op == 0x04 && !isScalar && bits <= 32) {
            // CLS (u=0) / CLZ (u=1)
            for (unsigned j = 0; j < width / bits; ++j) {
                u64 v = lane(a, j, bits);
                unsigned res = 0;
                if (u) {
                    res = v ? unsigned(std::countl_zero(v << (64 - bits))) : bits;
                } else {
                    bool top = (v >> (bits - 1)) & 1;
                    u64 shifted = (top ? ~v : v) << (64 - bits);
                    res = shifted ? unsigned(std::countl_zero(shifted)) - 1 : bits - 1;
                }
                put(j, bits, res);
            }
        } else if (op == 0x05 && !isScalar && bits == 8) {
            // CNT (u=0) / RBIT (u=1)
            for (unsigned j = 0; j < width / 8; ++j) {
                u8 v = u8(lane(a, j, 8));
                if (!u) {
                    put(j, 8, unsigned(std::popcount(v)));
                } else {
                    u8 rev = 0;
                    for (int k = 0; k < 8; ++k) rev = u8((rev << 1) | ((v >> k) & 1));
                    put(j, 8, rev);
                }
            }
        } else if (op == 0x03 || op == 0x07) {
            // SUQADD/USQADD (op=0x03), SQABS/SQNEG (op=0x07)
            unsigned count = isScalar ? 1 : (width / bits);
            for (unsigned j = 0; j < count; ++j) {
                u64 va = lane(a, j, bits), vd = lane(dest, j, bits), r = 0;
                if (op == 0x03)
                    r = !u ? satS(__int128(sign(vd, bits)) + __int128(va), bits)
                           : satU(__int128(vd) + __int128(sign(va, bits)), bits);
                else {
                    __int128 s = sign(va, bits);
                    r = satS(!u ? (s < 0 ? -s : s) : -s, bits);
                }
                put(j, bits, r);
            }
        } else if ((op == 0x1c || op == 0x1d) && (sz & 2)) {
            // FRECPE / FRSQRTE (op=0x1d), URECPE / URSQRTE (op=0x1c)
            if (op == 0x1d) {
                unsigned ebits = (sz & 1) ? 64 : 32;
                unsigned count = isScalar ? 1 : (width / ebits);
                for (unsigned j = 0; j < count; ++j) {
                    u64 v = lane(a, j, ebits);
                    if (ebits == 32) {
                        float f = std::bit_cast<float>(u32(v));
                        float r = estimate(f,u,fpsr);
                        put(j, 32, std::bit_cast<u32>(r));
                    } else {
                        double d0 = std::bit_cast<double>(v);
                        double r = estimate(d0,u,fpsr);
                        put(j, 64, std::bit_cast<u64>(r));
                    }
                }
            } else if (!isScalar && sz == 2) {
                for (unsigned j = 0; j < width / 32; ++j) {
                    u32 v = u32(lane(a, j, 32));
                    u32 r = v < (u ? 0x40000000u : 0x80000000u) ? UINT32_MAX
                            : estimateMantissa(v >> 23, u) << 23;
                    put(j, 32, r);
                }
            } else {
                unsupported("SIMD estimate");
            }
        } else if ((op == 0x16 || op == 0x17) && !u && !isScalar && sz == 0) {
            // FCVTN2 preserves the low half. FCVTL2 reads the upper half.
            if (op == 0x16 && q) out = dest;
            for (unsigned j=0; j<4; ++j) {
                unsigned part = j + (q ? 4 : 0);
                if (op == 0x16)
                    put(part,16,narrowHalf(std::bit_cast<float>(u32(lane(a,j,32))),fpcr,fpsr));
                else
                    put(j,32,std::bit_cast<u32>(widenHalf(u16(lane(a,part,16)),fpcr,fpsr)));
            }
        } else if ((op == 0x18 || op == 0x19) && !isScalar) {
            // FRINTN, FRINTA, FRINTP, FRINTX (op=0x18), FRINTM, FRINTZ, FRINTI (op=0x19)
            auto roundFp = [](double x, unsigned m) -> double {
                if (std::isnan(x) || std::isinf(x)) return x;
                switch (m) {
                    case 0: return std::nearbyint(x);
                    case 1: return std::ceil(x);
                    case 2: return std::floor(x);
                    case 3: return std::trunc(x);
                    default: return std::round(x);
                }
            };
            unsigned ebits = (sz & 1) ? 64 : 32;
            bool hi = (sz & 2) != 0;
            unsigned mode = (op == 0x18)
                ? (!hi ? (!u ? 0 : 4) : (!u ? 1 : 6))
                : (u ? 7 : (hi ? 3 : 2));
            for (unsigned j = 0; j < width / ebits; ++j) {
                u64 v = lane(a, j, ebits);
                double x = ebits == 32 ? double(std::bit_cast<float>(u32(v))) : std::bit_cast<double>(v);
                double r = roundFp(x, mode >= 6 ? (fpcr >> 22) & 3 : mode);
                if (mode == 6 && std::isfinite(x) && r != x) fpsr |= 16;
                put(j, ebits, ebits == 32 ? std::bit_cast<u32>(float(r)) : std::bit_cast<u64>(r));
            }
        } else if (op == 0x1a || op == 0x1b || (op == 0x1c && !(sz & 2))) {
            // FCVT{N,P,M,Z,A}{S,U}
            auto roundFp = [](double x, unsigned m) -> double {
                if (std::isnan(x) || std::isinf(x)) return x;
                switch (m) {
                    case 0: return std::nearbyint(x);
                    case 1: return std::ceil(x);
                    case 2: return std::floor(x);
                    case 3: return std::trunc(x);
                    default: return std::round(x);
                }
            };
            unsigned ebits = (sz & 1) ? 64 : 32;
            bool hi = (sz & 2) != 0;
            unsigned mode = op == 0x1a ? (hi ? 1 : 0) : op == 0x1b ? (hi ? 3 : 2) : 4;
            unsigned count = isScalar ? 1 : (width / ebits);
            for (unsigned j = 0; j < count; ++j) {
                u64 v = lane(a, j, ebits);
                double x = ebits == 32 ? double(std::bit_cast<float>(u32(v))) : std::bit_cast<double>(v);
                put(j, ebits, toInteger(roundFp(x, mode), ebits, u));
            }
        } else if (op == 0x1d && !(sz & 2)) {
            // SCVTF (u=0) / UCVTF (u=1)
            unsigned ebits = (sz & 1) ? 64 : 32;
            unsigned count = isScalar ? 1 : (width / ebits);
            for (unsigned j = 0; j < count; ++j) {
                u64 v = lane(a, j, ebits);
                double r = u ? double(v) : double(sign(v, ebits));
                put(j, ebits, ebits == 32 ? std::bit_cast<u32>(float(r)) : std::bit_cast<u64>(r));
            }
        } else if ((op == 0x0f || (op == 0x1f && u)) && !isScalar && (sz & 2)) {
            // FABS (op=0x0f, u=0), FNEG (op=0x0f, u=1), FSQRT (op=0x1f, u=1)
            unsigned ebits = (sz & 1) ? 64 : 32;
            for (unsigned j = 0; j < width / ebits; ++j) {
                u64 v = lane(a, j, ebits);
                if (ebits == 32) {
                    float f = std::bit_cast<float>(u32(v));
                    float r = op == 0x1f ? fpResult(std::sqrt(f),f,f) : (!u ? std::fabs(f) : -f);
                    put(j, 32, std::bit_cast<u32>(r));
                } else {
                    double d0 = std::bit_cast<double>(v);
                    double r = op == 0x1f ? fpResult(std::sqrt(d0),d0,d0) : (!u ? std::fabs(d0) : -d0);
                    put(j, 64, std::bit_cast<u64>(r));
                }
            }
        } else if ((op == 0x08 || op == 0x09 || (op == 0x0a && !u)) ||
                   ((op == 0x0c || op == 0x0d || (op == 0x0e && !u)) && (sz & 2))) {
            // CM{GT,GE,EQ,LE,LT} #0 and FCM{GT,GE,EQ,LE,LT} #0.0 (vector & scalar)
            bool fpCmp = op >= 0x0c;
            unsigned ebits = fpCmp ? ((sz & 1) ? 64 : 32) : bits;
            unsigned count = isScalar ? 1 : (width / ebits);
            for (unsigned j = 0; j < count; ++j) {
                u64 v = lane(a, j, ebits);
                bool hit = false;
                if (!fpCmp) {
                    i64 s = sign(v, ebits);
                    if (op == 0x08 && !u) hit = s > 0;
                    else if (op == 0x08 && u) hit = s >= 0;
                    else if (op == 0x09 && !u) hit = s == 0;
                    else if (op == 0x09 && u) hit = s <= 0;
                    else hit = s < 0;
                } else {
                    double x = ebits == 32 ? double(std::bit_cast<float>(u32(v))) : std::bit_cast<double>(v);
                    if (op == 0x0c && !u) hit = x > 0.0;
                    else if (op == 0x0c && u) hit = x >= 0.0;
                    else if (op == 0x0d && !u) hit = x == 0.0;
                    else if (op == 0x0d && u) hit = x <= 0.0;
                    else hit = x < 0.0;
                }
                put(j, ebits, hit ? mask(ebits) : 0);
            }
        } else if (op == 0x0b) {
            // ABS (u=0) / NEG (u=1) vector & scalar
            unsigned count = isScalar ? 1 : (width / bits);
            for (unsigned j = 0; j < count; ++j) {
                i64 s = sign(lane(a, j, bits), bits);
                put(j, bits, u ? u64(-s) : u64(s < 0 ? -s : s));
            }
        } else {
            unsupported("SIMD two-reg misc");
        }
    } else
        unsupported("SIMD");
    vec[d] = out;
}
} // namespace layer

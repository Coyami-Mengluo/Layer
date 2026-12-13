#include "vm.h"
#include <cmath>

namespace layer {
namespace {
// The host can be ARM or x86. Decode unaligned little-endian lanes the same on both.
template <class T, class F> Xmm combine(const Xmm& a, const Xmm& b, F func) {
    Xmm out{};
    for (int i = 0; i < int(16 / sizeof(T)); i++)
        out.put<T>(i, T(func(a.get<T>(i), b.get<T>(i))));
    return out;
}

template <class T, class U> T clampLane(U x) {
    return T(std::clamp<i64>(i64(x), std::numeric_limits<T>::min(), std::numeric_limits<T>::max()));
}

template <class D, class S> Xmm pack(const Xmm& a, const Xmm& b) {
    Xmm out{};
    int half = 16 / sizeof(S);
    for (int i = 0; i < half; i++) {
        out.put<D>(i, clampLane<D>(a.get<S>(i)));
        out.put<D>(i + half, clampLane<D>(b.get<S>(i)));
    }
    return out;
}

template <class I> I rounded(double v, int mode) {
    switch (mode) {
        case 0:
            v = std::nearbyint(v);
            break;
        case 1:
            v = std::floor(v);
            break;
        case 2:
            v = std::ceil(v);
            break;
        default:
            v = std::trunc(v);
    }
    double limit = std::ldexp(1.0, 8 * sizeof(I) - 1);
    if (!(v >= -limit && v < limit))
        return std::numeric_limits<I>::min();
    return I(v);
}

template <class T> Xmm floatingOp(Xmm a, const Xmm& b, u8 op, bool scalar, u8 pred) {
    const int count = scalar ? 1 : int(16 / sizeof(T));
    for (int i = 0; i < count; i++) {
        T x = a.get<T>(i), y = b.get<T>(i), v;
        switch (op) {
            case 0x51:
                v = std::sqrt(y);
                break;
            case 0x52:
                v = T(1) / std::sqrt(y);
                break;
            case 0x53:
                v = T(1) / y;
                break;
            case 0x58:
                v = x + y;
                break;
            case 0x59:
                v = x * y;
                break;
            case 0x5c:
                v = x - y;
                break;
            case 0x5d:
                v = x < y ? x : y;
                break;
            case 0x5e:
                v = x / y;
                break;
            case 0x5f:
                v = x > y ? x : y;
                break;
            case 0xc2: {
                bool nan = std::isnan(x) || std::isnan(y);
                bool yes[] = {x == y, x < y, x <= y, nan, x != y, !(x < y), !(x <= y), !nan};
                std::memset(a.b.data() + i * sizeof(T), yes[pred & 7] ? 255 : 0, sizeof(T));
                continue;
            }
            default:
                throw Fault{6};
        }
        a.put<T>(i, v);
    }
    return a;
}

bool hasImmediate(u8 op) {
    return (op >= 0x70 && op <= 0x73) || op == 0xc2 || (op >= 0xc4 && op <= 0xc6);
}

bool mmxOpcode(u8 op) {
    return (op >= 0x60 && op <= 0x76) || op == 0x7e || op == 0x7f || op == 0xc4 || op == 0xc5 ||
           (op >= 0xd1 && op <= 0xfe && op != 0xd6 && op != 0xe6);
}

bool vectorOpcode(u8 op) {
    return (op >= 0x10 && op <= 0x17) || (op >= 0x28 && op <= 0x2f) || (op >= 0x50 && op <= 0x7f) ||
           (op >= 0xc2 && op <= 0xc6) || (op >= 0xd0 && op <= 0xfe);
}
} // namespace

// Effective addresses and immediate bytes are decoded by the appropriate CPU.
// All arithmetic and shuffles are identical in 32-bit and long mode.
struct SseOperation {
    Machine& machine;
    LongCpu* cpu;
    Xmm* xmm;
    int rm;
    u64 address;
    int k, width;
    bool f3, f2, p66, mmx;
    u64 flags;
    u32 mxcsr;

    u64 read(int n) const {
        if (cpu)
            return cpu->read({rm, address}, n);
        return rm >= 0 ? machine.get(rm, n) : machine.linearRead(u32(address), n);
    }

    void write(int n, u64 v) const {
        if (cpu)
            cpu->write({rm, address}, n, v);
        else if (rm >= 0)
            machine.set(rm, n, u32(v));
        else
            machine.linearWrite(u32(address), n, u32(v));
    }

    void putreg(int i, int n, u64 v) const {
        if (cpu)
            cpu->putreg(i, n, v);
        else
            machine.set(i, n, u32(v));
    }

    u64 reg(int i, int n) const { return cpu ? cpu->reg(i, n) : machine.get(i, n); }

    Xmm vread(int n = 16) const {
        if (mmx)
            n = 8;
        if (rm >= 0)
            return xmm[rm];
        if (cpu)
            return cpu->vread({rm, address}, n);
        Xmm result{};
        for (int at = 0; at < n; at += 4)
            result.put<u32>(at / 4, machine.linearRead(u32(address + at), 4));
        return result;
    }

    void vwrite(const Xmm& v, int n) const {
        if (mmx)
            n = 8;
        if (rm >= 0) {
            for (int i = 0; i < n; i++)
                xmm[rm].b[i] = v.b[i];
        } else if (cpu)
            cpu->vwrite({rm, address}, v, n);
        else {
            for (int at = 0; at < n; at += 4)
                machine.linearWrite(u32(address + at), 4, v.get<u32>(at / 4));
        }
    }

    void execute(u8 op, u8 m, u8 imm8);
};

void Machine::vector(u8 op, const Prefix& p) {
    if (op == 0x77) {
        mmActive = false;
        fpTag = 0;
        return;
    }
    if (!vectorOpcode(op))
        throw Fault{6};
    if (cr0 & 8)
        throw Fault{7};
    u8 m = next();
    auto o = decode(m, p);
    u32 a = o.reg < 0 ? seg[o.seg].base + o.offset : 0;
    bool mmx = mmxOpcode(op) && !p.repeat && p.op32 == seg[CS].big();
    SseOperation sse{*this,
                     nullptr,
                     mmx ? mm : xmm,
                     o.reg,
                     a,
                     (m >> 3) & 7,
                     4,
                     p.repeat == 0xf3,
                     p.repeat == 0xf2,
                     p.op32 != seg[CS].big(),
                     mmx,
                     flags,
                     mxcsr};
    sse.execute(op, m, hasImmediate(op) ? next() : 0);
    flags = u32(sse.flags);
    if (mmx) {
        mmActive = true;
        fpTag = 255;
        fpuStatus &= ~0x3800;
    }
}

void LongCpu::vector(u8 op, Pref& p) {
    if (op == 0x77) {
        mmActive = false;
        tags = 0;
        return;
    }
    if (!vectorOpcode(op))
        throw Fault{6};
    if (cr0 & 8)
        throw Fault{7};
    u8 m = byte();
    bool extra = hasImmediate(op);
    auto o = decode(m, p, extra);
    bool mmx = mmxOpcode(op) && !p.rep && !p.opsize;
    if (mmx && ((p.reg(m) > 7 && op != 0xd7 && op != 0xc5) ||
                (o.k > 7 && op != 0x6e && op != 0x7e && op != 0xc4)))
        throw Fault{6};
    if (mmx && p.reg(m) > 7)
        throw Fault{6};
    SseOperation sse{
            bus,           this,          mmx ? mm : xmm, o.k, o.addr, p.reg(m), (p.rex & 8) ? 8 : 4,
            p.rep == 0xf3, p.rep == 0xf2, p.opsize,       mmx, flags,  mxcsr};
    sse.execute(op, m, extra ? byte() : 0);
    flags = sse.flags;
    if (mmx) {
        mmActive = true;
        tags = 255;
        fsw &= ~0x3800;
    }
}

void SseOperation::execute(u8 op, u8 m, u8 imm8) {
    bool immediate = hasImmediate(op);
    bool scalar = f2 || f3, dbl = f2 || p66;
    Xmm& a = xmm[k];
    const int length = f3 ? 4 : f2 ? 8 : 16;
    const int bytes = mmx ? 8 : 16;
    int rounding = (mxcsr >> 13) & 3;
    switch (op) {
        case 0x10:
        case 0x28:
        case 0x6f: {
            int n = op == 0x10 ? length : 16;
            Xmm b = vread(n);
            if (n == 16 || rm < 0)
                a = b;
            else
                std::memcpy(a.b.data(), b.b.data(), n);
            return;
        }
        case 0x11:
        case 0x29:
        case 0x2b:
        case 0x7f:
        case 0xe7:
            vwrite(a, op == 0x11 ? length : 16);
            return;
        case 0x12:
        case 0x16: {
            Xmm b = vread(f3 ? 16 : 8);
            if (f3) {
                for (int i = 0; i < 4; i++)
                    a.put<u32>(i, b.get<u32>((i & 2) | (op == 0x16)));
            } else if (f2) {
                a.put<u64>(0, b.get<u64>());
                a.put<u64>(1, b.get<u64>());
            } else
                a.put<u64>(op == 0x16, b.get<u64>(op == 0x12 && rm >= 0));
            return;
        }
        case 0x13:
        case 0x17: {
            Xmm b{};
            b.put<u64>(0, a.get<u64>(op == 0x17));
            vwrite(b, 8);
            return;
        }
        case 0x6e: {
            u64 v = read(width);
            a = {};
            a.put<u64>(0, v);
            return;
        }
        case 0x7e:
            if (f3) {
                u64 v = vread(8).get<u64>();
                a = {};
                a.put<u64>(0, v);
            } else
                write(width, a.get<u64>());
            return;
        case 0xd6: {
            if (!p66)
                throw Fault{6};
            Xmm b{};
            b.put<u64>(0, a.get<u64>());
            vwrite(b, rm >= 0 ? 16 : 8);
            return;
        }
        case 0x50:
        case 0xd7: {
            if (rm < 0)
                throw Fault{6};
            int n = op == 0xd7 ? 1 : dbl ? 8 : 4;
            u32 bits = 0;
            for (int i = 0; i < bytes / n; i++)
                bits |= u32(xmm[rm].b[(i + 1) * n - 1] >> 7) << i;
            putreg(k, 4, bits);
            return;
        }
        case 0xc3:
            write(width, reg(k, width));
            return;
        case 0xc4:
            a.put<u16>(imm8 & (mmx ? 3 : 7), read(2));
            return;
        case 0xc5:
            if (rm < 0)
                throw Fault{6};
            putreg(k, 4, xmm[rm].get<u16>(imm8 & (mmx ? 3 : 7)));
            return;
        case 0x2a: {
            if (!scalar)
                throw Fault{6};
            i64 val = LongCpu::sx(read(width), width);
            if (f3)
                a.put<float>(0, float(val));
            else
                a.put<double>(0, double(val));
            return;
        }
        case 0x2c:
        case 0x2d: {
            if (!scalar)
                throw Fault{6};
            Xmm b = vread(length);
            double v = f3 ? double(b.get<float>()) : b.get<double>();
            int mode = op == 0x2c ? 3 : rounding;
            putreg(k, width, width == 8 ? rounded<i64>(v, mode) : rounded<i32>(v, mode));
            return;
        }
        case 0x2e:
        case 0x2f: {
            Xmm b = vread(dbl ? 8 : 4);
            double x = dbl ? a.get<double>() : a.get<float>(), y = dbl ? b.get<double>() : b.get<float>();
            flags &= ~u64(mathFlags);
            if (std::isnan(x) || std::isnan(y))
                flags |= ZF | PF | CF;
            else if (x == y)
                flags |= ZF;
            else if (x < y)
                flags |= CF;
            return;
        }
        case 0x5a: {
            Xmm b = vread(scalar ? length : dbl ? 16 : 8);
            if (!scalar)
                a = {};
            for (int i = 0; i < (scalar ? 1 : 2); i++) {
                if (dbl)
                    a.put<float>(i, float(b.get<double>(i)));
                else
                    a.put<double>(i, b.get<float>(i));
            }
            return;
        }
        case 0x5b: {
            Xmm b = vread();
            for (int i = 0; i < 4; i++) {
                if (p66 || f3)
                    a.put<i32>(i, rounded<i32>(b.get<float>(i), f3 ? 3 : rounding));
                else
                    a.put<float>(i, float(b.get<i32>(i)));
            }
            return;
        }
        case 0xe6: {
            Xmm b = vread(f3 ? 8 : 16);
            a = {};
            for (int i = 0; i < 2; i++) {
                if (f3)
                    a.put<double>(i, b.get<i32>(i));
                else
                    a.put<i32>(i, rounded<i32>(b.get<double>(i), p66 ? 3 : rounding));
            }
            return;
        }
        case 0x51:
        case 0x52:
        case 0x53:
        case 0x58:
        case 0x59:
        case 0x5c:
        case 0x5d:
        case 0x5e:
        case 0x5f:
        case 0xc2: {
            Xmm b = vread(length);
            a = dbl ? floatingOp<double>(a, b, op, scalar, imm8)
                    : floatingOp<float>(a, b, op, scalar, imm8);
            return;
        }
    }
    if ((op >= 0x71 && op <= 0x73) || (op >= 0xd1 && op <= 0xd3) || (op == 0xe1 || op == 0xe2) ||
        (op >= 0xf1 && op <= 0xf3)) {
        int form = immediate ? ((m >> 3) & 7) : (op >> 3) & 6;
        if ((!p66 && !mmx) || (immediate && rm < 0))
            throw Fault{6};
        Xmm& dst = immediate ? xmm[rm] : a;
        u64 amount = immediate ? imm8 : vread().get<u64>();
        unsigned bits = 8u << (op & 3);
        Xmm out{};
        if (op == 0x73 && (form == 3 || form == 7)) {
            if (amount < 16)
                for (int i = 0; i < 16 - int(amount); i++)
                    out.b[i + (form == 7 ? int(amount) : 0)] = dst.b[i + (form == 3 ? int(amount) : 0)];
        } else {
            if (form != 2 && form != 4 && form != 6)
                throw Fault{6};
            int n = bits / 8;
            unsigned count = unsigned(std::min<u64>(bits, amount));
            for (int i = 0; i < 16; i += n) {
                u64 v = 0;
                std::memcpy(&v, dst.b.data() + i, n);
                if (form == 4)
                    v = u64(LongCpu::sx(v, n) >> std::min(count, bits - 1));
                else if (count == bits)
                    v = 0;
                else
                    v = form == 2 ? v >> count : v << count;
                std::memcpy(out.b.data() + i, &v, n);
            }
        }
        dst = out;
        return;
    }
    if (op == 0x14 || op == 0x15 || (op >= 0x60 && op <= 0x62) || (op >= 0x68 && op <= 0x6a) ||
        op == 0x6c || op == 0x6d) {
        int n = op < 0x60 ? (p66 ? 8 : 4) : op >= 0x6c ? 8 : 1 << (op & 3);
        bool hi = op < 0x60 || op >= 0x6c ? op & 1 : op & 8;
        Xmm b = vread(), dst{};
        if (n > bytes / 2)
            throw Fault{6};
        for (int i = 0; i < bytes / 2; i += n) {
            std::memcpy(dst.b.data() + 2 * i, a.b.data() + (hi ? bytes / 2 : 0) + i, n);
            std::memcpy(dst.b.data() + 2 * i + n, b.b.data() + (hi ? bytes / 2 : 0) + i, n);
        }
        a = dst;
        return;
    }
    Xmm b = vread(), dst{};
    if (mmx && (op == 0x63 || op == 0x67 || op == 0x6b)) {
        a.put<u64>(1, b.get<u64>());
        b = {};
    }
    switch (op) {
        case 0x54:
        case 0xdb:
            a = combine<u64>(a, b, [](u64 x, u64 y) { return x & y; });
            return;
        case 0x55:
        case 0xdf:
            a = combine<u64>(a, b, [](u64 x, u64 y) { return ~x & y; });
            return;
        case 0x56:
        case 0xeb:
            a = combine<u64>(a, b, [](u64 x, u64 y) { return x | y; });
            return;
        case 0x57:
        case 0xef:
            a = combine<u64>(a, b, [](u64 x, u64 y) { return x ^ y; });
            return;
        case 0x63:
            a = pack<i8, i16>(a, b);
            return;
        case 0x67:
            a = pack<u8, i16>(a, b);
            return;
        case 0x6b:
            a = pack<i16, i32>(a, b);
            return;
        case 0x70: {
            dst = b;
            for (int i = 0; i < 4; i++) {
                int src = (imm8 >> (2 * i)) & 3;
                if (p66)
                    dst.put<u32>(i, b.get<u32>(src));
                else {
                    int half = f3 ? 4 : 0;
                    dst.put<u16>(half + i, b.get<u16>(half + src));
                }
            }
            break;
        }
        case 0xc6: {
            if (p66) {
                dst.put<u64>(0, a.get<u64>(imm8 & 1));
                dst.put<u64>(1, b.get<u64>((imm8 >> 1) & 1));
            } else
                for (int i = 0; i < 4; i++)
                    dst.put<u32>(i, (i < 2 ? a : b).get<u32>((imm8 >> (i * 2)) & 3));
            break;
        }
        case 0x64:
        case 0x65:
        case 0x66:
        case 0x74:
        case 0x75:
        case 0x76: {
            auto cmp = [op](auto x, auto y) { return (op < 0x70 ? x > y : x == y) ? -1 : 0; };
            if ((op & 3) == 0)
                dst = combine<i8>(a, b, cmp);
            else if ((op & 3) == 1)
                dst = combine<i16>(a, b, cmp);
            else
                dst = combine<i32>(a, b, cmp);
            break;
        }
        case 0xd4:
        case 0xf8:
        case 0xf9:
        case 0xfa:
        case 0xfb:
        case 0xfc:
        case 0xfd:
        case 0xfe: {
            auto sum = [op](auto x, auto y) { return op == 0xd4 || op >= 0xfc ? x + y : x - y; };
            int n = op == 0xd4 ? 3 : op & 3;
            dst = n == 0   ? combine<u8>(a, b, sum)
                  : n == 1 ? combine<u16>(a, b, sum)
                  : n == 2 ? combine<u32>(a, b, sum)
                           : combine<u64>(a, b, sum);
            break;
        }
        case 0xd8:
        case 0xd9:
        case 0xdc:
        case 0xdd:
        case 0xe8:
        case 0xe9:
        case 0xec:
        case 0xed: {
            auto sat = [op](auto x, auto y) { return clampLane<decltype(x)>(op & 4 ? x + y : x - y); };
            if (op < 0xe0)
                dst = op & 1 ? combine<u16>(a, b, sat) : combine<u8>(a, b, sat);
            else
                dst = op & 1 ? combine<i16>(a, b, sat) : combine<i8>(a, b, sat);
            break;
        }
        case 0xda:
        case 0xde:
        case 0xea:
        case 0xee: {
            auto choose = [op](auto x, auto y) { return op & 4 ? std::max(x, y) : std::min(x, y); };
            dst = op < 0xe0 ? combine<u8>(a, b, choose) : combine<i16>(a, b, choose);
            break;
        }
        case 0xe0:
        case 0xe3: {
            auto avg = [](auto x, auto y) { return (x + y + 1) >> 1; };
            dst = op == 0xe0 ? combine<u8>(a, b, avg) : combine<u16>(a, b, avg);
            break;
        }
        case 0xd5:
            dst = combine<u16>(a, b, [](u16 x, u16 y) { return u32(x) * y; });
            break;
        case 0xe4:
            dst = combine<u16>(a, b, [](u16 x, u16 y) { return (u32(x) * y) >> 16; });
            break;
        case 0xe5:
            dst = combine<i16>(a, b, [](i16 x, i16 y) { return (i32(x) * y) >> 16; });
            break;
        case 0xf4:
            for (int i = 0; i < 2; i++)
                dst.put<u64>(i, u64(a.get<u32>(2 * i)) * b.get<u32>(2 * i));
            break;
        case 0xf5:
            for (int i = 0; i < 4; i++)
                dst.put<u32>(i, u32(a.get<i16>(2 * i) * b.get<i16>(2 * i)) +
                                        u32(a.get<i16>(2 * i + 1) * b.get<i16>(2 * i + 1)));
            break;
        case 0xf6:
            for (int i = 0; i < 2; i++) {
                int sum = 0;
                for (int j = 0; j < 8; j++)
                    sum += std::abs(a.b[8 * i + j] - b.b[8 * i + j]);
                dst.put<u64>(i, sum);
            }
            break;
        default:
            throw Fault{6};
    }
    a = dst;
}
} // namespace layer

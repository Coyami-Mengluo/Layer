#include "arm64.h"
#include "vm.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace layer {
// AArch32 is used only by user tasks on an AArch64 kernel. R0..R14
// alias W0..W14, including the user SP and LR. ITSTATE lives in CPSR
// so IRQs, page faults and checkpoints retain the interrupted predicate.
struct Arm32 {
    Arm64& a;
    u32& ps;
    u32 at, ip;
    bool thumb;
    static constexpr u32 N = Arm64::N, Z = Arm64::Z, C = Arm64::C, V = Arm64::V;
    static constexpr u32 itMask = 0x0600fc00u;
    unsigned it;

    explicit Arm32(Arm64& c)
        : a(c), ps(c.ps), at(u32(c.here)), ip(at + ((ps & 32) ? 4 : 8)), thumb(ps & 32),
          it(((ps >> 25) & 3) | ((ps >> 8) & 252)) {}

    u32 r(unsigned n) const { return n == 15 ? ip : u32(a.x[n]); }

    void bx(u32 v) {
        ps = (ps & ~32u) | ((v & 1) << 5);
        a.pc = v & ((v & 1) ? ~1u : ~3u);
    }

    void w(unsigned n, u32 v) {
        if (n != 15)
            a.x[n] = v;
        else if (thumb)
            a.pc = v & ~1u;
        else
            bx(v);
    }

    void writeFlags(unsigned fields, u32 v) {
        u32 mask = ((fields & 8) ? 0xf8000000u : 0) | ((fields & 4) ? 0xf0000u : 0);
        ps = (ps & ~mask) | (v & mask);
    }

    void nz(u32 v) { ps = (ps & ~(N | Z)) | (v & N) | (v ? 0 : Z); }

    void carry(bool bit) { ps = (ps & ~C) | (bit ? C : 0); }

    u32 sum(u32 lhs, u32 rhs, bool cin, bool flags) {
        u32 v = lhs + rhs + u32(cin);
        if (flags)
            a.flags(lhs, rhs, v, false);
        return v;
    }

    u32 shift(u32 v, unsigned mode, unsigned n, bool flags, bool byReg = false) {
        if (!n) {
            if (byReg || mode == 0)
                return v;
            if (mode == 3) {
                u32 t = (v >> 1) | ((ps & C) << 2);
                if (flags)
                    carry(v & 1);
                return t;
            }
            n = 32;
        }
        bool bit;
        switch (mode) {
            case 0:
                bit = n <= 32 && ((v >> (32 - n)) & 1);
                v = n < 32 ? v << n : 0;
                break;
            case 1:
                bit = n <= 32 && ((v >> (n - 1)) & 1);
                v = n < 32 ? v >> n : 0;
                break;
            case 2:
                bit = (v >> std::min(31u, n - 1)) & 1;
                v = u32(i32(v) >> std::min(31u, n));
                break;
            default:
                v = std::rotr(v, int(n));
                bit = v >> 31;
                break;
        }
        if (flags)
            carry(bit);
        return v;
    }

    void alu(unsigned op, unsigned d, u32 u, u32 v, bool s) {
        bool c = ps & C;
        switch (op) {
            case 0:
            case 8:
                v &= u;
                break;
            case 1:
            case 9:
                v ^= u;
                break;
            case 2:
            case 10:
                v = sum(u, ~v, 1, s);
                break;
            case 3:
                v = sum(v, ~u, 1, s);
                break;
            case 4:
            case 11:
                v = sum(u, v, 0, s);
                break;
            case 5:
                v = sum(u, v, c, s);
                break;
            case 6:
                v = sum(u, ~v, c, s);
                break;
            case 7:
                v = sum(v, ~u, c, s);
                break;
            case 12:
                v |= u;
                break;
            case 13:
                break;
            case 14:
                v = u & ~v;
                break;
            case 15:
                v = ~v;
                break;
        }
        if (s && (op < 2 || op == 8 || op == 9 || op >= 12))
            nz(v);
        if (op < 8 || op > 11)
            w(d, v);
    }

    bool mem(bool load, unsigned reg, u32 address, unsigned size = 4, bool sx = false) {
        if (!load)
            return a.store(address, size, r(reg));
        u64 v;
        if (!a.load(address, size, v))
            return false;
        if (sx)
            v = Arm64::sign(v, size * 8);
        if (reg == 15)
            bx(u32(v));
        else
            w(reg, u32(v));
        return true;
    }

    void multi(bool load, unsigned base, unsigned list, bool up, bool before, bool update) {
        u32 count = 4 * std::popcount(list), addr = r(base);
        u32 end = up ? addr + count : addr - count;
        if (!up)
            addr = end;
        if (up == before)
            addr += 4;
        for (unsigned n = 0; n < 16; n++) {
            if (!(list & (1u << n)))
                continue;
            if (!mem(load, n, addr))
                return;
            addr += 4;
        }
        if (update && (!load || !(list & (1u << base))))
            w(base, end);
    }

    void svc(u32 imm) {
        a.exception((0x11u << 26) | (thumb ? 0 : 1u << 25) | (imm & 65535), 0, u32(a.pc));
    }

    void exclusive(bool load, unsigned sz, unsigned b, unsigned t, unsigned t2, unsigned d, u32 off = 0) {
        u32 va = r(b) + off;
        auto access = load ? Arm64::Read : Arm64::Write;
        if (va & (sz - 1)) {
            (void)a.abort(va, access, 0x21);
            return;
        }
        u64 p;
        if (!a.translate(va, access, p))
            return;
        if (p - Arm64::base > a.m.ram.size() - sz) {
            (void)a.abort(va, access, 0x10);
            return;
        }
        auto guard = a.lockDevice();
        if (load) {
            u64 val = a.readRam(u32(p - Arm64::base), sz);
            a.reserveAddress(p, sz);
            w(t, u32(val));
            if (sz == 8)
                w(t2, u32(val >> 32));
        } else {
            bool ok = a.exclusive == p && a.exclusiveSize == sz;
            a.clearExclusive();
            if (ok) {
                u64 val = r(t);
                if (sz == 8)
                    val |= u64(r(t2)) << 32;
                a.writeRam(u32(p - Arm64::base), sz, val);
            }
            w(d, !ok);
        }
    }

    static u32 rev(u32 v, unsigned kind) {
        u32 swapped = ((v & 0xff00ff) << 8) | ((v >> 8) & 0xff00ff);
        if (!kind)
            return std::rotr(swapped, 16);
        if (kind == 1)
            return swapped;
        if (kind == 3)
            return u32(i32(int16_t(swapped)));
        v = std::rotr(swapped, 16);
        v = ((v & 0xf0f0f0f) << 4) | ((v >> 4) & 0xf0f0f0f);
        v = ((v & 0x33333333) << 2) | ((v >> 2) & 0x33333333);
        return ((v & 0x55555555) << 1) | ((v >> 1) & 0x55555555);
    }

    static u32 ext(u32 v, unsigned kind) {
        return kind == 0   ? u32(i32(int16_t(v)))
               : kind == 1 ? u32(i32(int8_t(v)))
               : kind == 2 ? v & 65535
                           : v & 255;
    }

    u32 pairBytes(unsigned base, u32 v, unsigned rotate, bool uns) {
        u32 add = base == 15 ? 0 : r(base);
        v = std::rotr(v, int(rotate * 8));
        auto lane = [&](unsigned shift) {
            u32 x = u8(v >> shift);
            return ((add >> shift) + (uns ? x : u32(i8(x)))) & 65535;
        };
        return lane(0) | (lane(16) << 16);
    }

    i64 saturate(i64 v, unsigned bits, bool uns) {
        i64 limit = i64(1) << bits;
        i64 value = std::clamp<i64>(v, uns ? 0 : -limit, limit - 1);
        if (value != v)
            ps |= 1 << 27;
        return value;
    }

    void sat(unsigned dest, u32 v, unsigned width, bool uns, bool pair) {
        if (pair) {
            u32 lo = u16(saturate(i16(v), width, uns));
            u32 hi = u16(saturate(i16(v >> 16), width, uns));
            w(dest, lo | (hi << 16));
        } else
            w(dest, u32(saturate(i32(v), width, uns)));
    }

    void qadd(unsigned dest, u32 l, u32 rhs, bool twice, bool subtract) {
        i64 y = i32(rhs);
        if (twice)
            y = saturate(y * 2, 31, false);
        w(dest, u32(saturate(i32(l) + (subtract ? -y : y), 31, false)));
    }

    static u32 divide(u32 l, u32 r, bool uns) {
        if (!r)
            return 0;
        if (uns)
            return l / r;
        return u32(i64(i32(l)) / i32(r));
    }

    void bitfield(unsigned op, unsigned d, unsigned n, unsigned lsb, unsigned count) {
        if (op == 1) {
            if (count < lsb)
                a.unsupported("bit field");
            u32 mask = u32(Arm64::mask(count + 1 - lsb)) << lsb;
            w(d, (r(d) & ~mask) | ((n == 15 ? 0 : r(n) << lsb) & mask));
        } else {
            u32 v = r(n) >> lsb;
            w(d, op ? u32(v & Arm64::mask(count + 1)) : u32(Arm64::sign(v, count + 1)));
        }
    }

    void parallel(unsigned d, u32 l, u32 rhs, bool sub, unsigned bits, unsigned kind) {
        u32 mask = u32(Arm64::mask(bits)), result = 0, ge = 0;
        bool uns = kind & 4;
        for (unsigned pos = 0; pos < 32; pos += bits) {
            i64 x = (l >> pos) & mask, y = (rhs >> pos) & mask;
            if (!uns) {
                x = Arm64::sign(x, bits);
                y = Arm64::sign(y, bits);
            }
            i64 val = sub ? x - y : x + y;
            if ((kind & 3) == 1)
                val = std::clamp<i64>(val, uns ? 0 : -i64((mask + 1) >> 1), uns ? mask : mask >> 1);
            else if (kind & 2)
                val >>= 1;
            else if ((uns && !sub) ? val > mask : val >= 0)
                ge |= (bits == 8 ? 1u : 3u) << (pos / 8);
            result |= (u32(val) & mask) << pos;
        }
        if (!(kind & 3))
            ps = (ps & ~0xf0000u) | (ge << 16);
        w(d, result);
    }

    void selectBytes(unsigned d, u32 x, u32 y) {
        u32 mask = 0;
        for (unsigned j = 0; j < 4; j++)
            if (ps & (1u << (16 + j)))
                mask |= 255u << (8 * j);
        w(d, (x & mask) | (y & ~mask));
    }

    // Halfword DSP instructions select signed halves independently.
    // Short accumulates set the sticky Q flag on signed overflow.
    void dsp(unsigned op, unsigned kind, unsigned d, unsigned acc, u32 l, u32 rhs) {
        auto half = [](u32 v, bool top) -> i64 { return i16(v >> (top ? 16 : 0)); };
        u32 add = acc == 15 ? 0 : r(acc);
        i64 value = 0;
        if (op == 1)
            value = half(l, kind & 2) * half(rhs, kind & 1);
        else if (op == 2 || op == 4) {
            value = half(l, false) * half(rhs, kind & 1);
            i64 other = half(l, true) * half(rhs, !(kind & 1));
            value += op == 2 ? other : -other;
        } else if (op == 3)
            value = (i64(i32(l)) * half(rhs, kind & 1)) >> 16;
        else if (op == 5 || op == 6) {
            u64 product = u64(i64(i32(l)) * i32(rhs));
            u64 v = (u64(add) << 32) + (op == 6 ? 0 - product : product);
            w(d, u32((v + ((kind & 1) ? 0x80000000ULL : 0)) >> 32));
            return;
        } else if (op == 7) {
            for (unsigned j = 0; j < 32; j += 8)
                add += std::abs(int(u8(l >> j)) - int(u8(rhs >> j)));
            w(d, add);
            return;
        } else
            a.unsupported("DSP multiply");
        if (kind & 8) {
            u64 v = ((u64(r(d)) << 32) | add) + u64(value);
            w(d, u32(v >> 32));
            w(acc, u32(v));
            return;
        }
        value += i32(add);
        if (value > INT32_MAX || value < INT32_MIN)
            ps |= 1u << 27;
        w(d, u32(value));
    }

    void thumb16(u32 i);
    void thumb32(u32 i);
    void arm(u32 i);

    u64& dr(unsigned i) { return (i & 1) ? a.vec[i >> 1].hi : a.vec[i >> 1].lo; }

    u32 sr(unsigned i) { return u32(dr(i >> 1) >> (32 * (i & 1))); }

    void sr(unsigned i, u32 v) {
        u64& out = dr(i >> 1);
        out = (i & 1) ? (out & 0xffffffffu) | (u64(v) << 32) : (out & 0xffffffff00000000ULL) | v;
    }

    template <typename T> bool fp(u32 i);
    bool coprocessor(u32 i);
    bool neon(u32 i);

    bool fetch(u32 addr, unsigned size, u32& result) {
        if (addr & (size - 1))
            return a.abort(addr, Arm64::Execute, 0x21);
        u64 p;
        if (!a.translate(addr, Arm64::Execute, p))
            return false;
        if (p - Arm64::base > a.m.ram.size() - size)
            return a.abort(addr, Arm64::Execute, 0x10);
        result = u32(a.readRam(u32(p - Arm64::base), size));
        return true;
    }

    void run() {
        u32 i;
        if (!fetch(at, thumb ? 2 : 4, i))
            return;
        if (!thumb) {
            a.last = i;
            a.pc = at + 4;
            if (a.cond(i >> 28))
                arm(i);
            return;
        }
        bool wide = i >= 0xe800;
        if (wide) {
            u32 tail;
            if (!fetch(at + 2, 2, tail))
                return;
            i = (i << 16) | tail;
        }
        a.last = i;
        a.pc = at + (wide ? 4 : 2);
        if (!it || a.cond(it >> 4)) {
            if (wide)
                thumb32(i);
            else
                thumb16(i);
        }
        if (it && (ps & 16)) {
            unsigned next = (it & 7) ? (it & 224) | ((it << 1) & 31) : 0;
            ps = (ps & ~itMask) | ((next & 3) << 25) | ((next & 252) << 8);
        }
    }
};

void Arm64::run32() {
    Arm32(*this).run();
}

void Arm32::thumb16(u32 i) {
    unsigned d = i & 7, n = (i >> 3) & 7, m = (i >> 6) & 7, rd = (i >> 8) & 7;
    u32 k = i & 255;
    bool s = !it;
    if (i < 0x1800) {
        u32 v = shift(r(n), i >> 11, i >> 6 & 31, s);
        if (s)
            nz(v);
        w(d, v);
    } else if (i < 0x2000) {
        alu((i & 512) ? 2 : 4, d, r(n), (i & 1024) ? m : r(m), s);
    } else if (i < 0x4000) {
        unsigned op = (i >> 11) & 3;
        alu(op == 0 ? 13 : op == 1 ? 10 : op == 2 ? 4 : 2, rd, r(rd), k, op == 1 || s);
    } else if (i < 0x4400) {
        unsigned op = i >> 6 & 15;
        if ((op >= 2 && op <= 4) || op == 7) {
            u32 v = shift(r(d), op == 7 ? 3 : op - 2, r(n) & 255, s, true);
            if (s)
                nz(v);
            w(d, v);
        } else if (op == 9)
            alu(2, d, 0, r(n), s);
        else if (op == 13) {
            u32 v = r(d) * r(n);
            if (s)
                nz(v);
            w(d, v);
        } else
            alu(op, d, r(d), r(n), s || op == 8 || op == 10 || op == 11);
    } else if (i < 0x4800) {
        d |= i >> 4 & 8;
        u32 v = r((i >> 3) & 15);
        switch ((i >> 8) & 3) {
            case 0:
                w(d, r(d) + v);
                break;
            case 1:
                alu(10, d, r(d), v, true);
                break;
            case 2:
                w(d, v);
                break;
            case 3:
                if (i & 128)
                    w(14, u32(a.pc) | 1);
                bx(v);
                break;
        }
    } else if (i < 0x5000)
        mem(true, rd, (ip & ~3u) + k * 4);
    else if (i < 0x6000) {
        constexpr unsigned sizes[] = {4, 2, 1, 1, 4, 2, 1, 2};
        unsigned op = i >> 9 & 7;
        mem(op >= 3, d, r(n) + r(m), sizes[op], op == 3 || op == 7);
    } else if (i < 0x9000) {
        unsigned size = i >= 0x8000 ? 2 : (i & 4096) ? 1 : 4;
        mem(i & 2048, d, r(n) + ((i >> 6) & 31) * size, size);
    } else if (i < 0xa000)
        mem(i & 2048, rd, r(13) + k * 4);
    else if (i < 0xb000)
        w(rd, ((i & 2048) ? r(13) : ip & ~3u) + k * 4);
    else if (i < 0xb100)
        w(13, r(13) + ((i & 128) ? 0u - 4 * (i & 127) : 4 * (i & 127)));
    else if ((i & 0xf500) == 0xb100) {
        if (bool(r(d)) == bool(i & 2048))
            a.pc = ip + (i >> 3 & 0x40) + (i >> 2 & 62);
    } else if ((i & 0xff00) == 0xb200)
        w(d, ext(r(n), m & 3));
    else if ((i & 0xf600) == 0xb400) {
        bool pop = i & 2048;
        multi(pop, 13, k | ((i & 256) ? pop ? 32768 : 16384 : 0), pop, !pop, true);
    } else if ((i & 0xff00) == 0xba00 && ((m & 3) != 2))
        w(d, rev(r(n), m & 3));
    else if ((i & 0xff00) == 0xbf00) {
        if (k & 15) {
            if (it || k >= 0xf0)
                a.unsupported("IT");
            ps = (ps & ~itMask) | ((k & 3) << 25) | ((k & 252) << 8);
        }
    } else if ((i & 0xf000) == 0xc000)
        multi(i & 2048, rd, k, true, false, true);
    else if (i >= 0xd000 && i < 0xde00) {
        if (a.cond(i >> 8 & 15))
            a.pc = ip + u32(Arm64::sign(k * 2, 9));
    } else if ((i >> 8) == 0xdf)
        svc(k);
    else if (i >= 0xe000)
        a.pc = ip + u32(Arm64::sign((i & 2047) * 2, 12));
    else
        a.unsupported("instruction");
}

void Arm32::arm(u32 i) {
    unsigned d = (i >> 12) & 15, n = (i >> 16) & 15, m = i & 15, b = i >> 8 & 15;
    bool imm = i & (1 << 25), pre = i & (1 << 24), up = i & (1 << 23), wr = i & (1 << 21),
         s = i & (1 << 20);
    if ((i & 0xe000000) == 0xa000000) {
        u32 dest = ip + u32(Arm64::sign((i & 0xffffff) * 4, 26));
        if (pre || (i >> 28) == 15)
            w(14, u32(a.pc));
        if ((i >> 28) == 15)
            bx(dest | ((i >> 23) & 2) | 1);
        else
            a.pc = dest;
    } else if ((i >> 28) == 15) {
        if ((i & 0xfffffff0) == 0xf57ff010)
            a.clearExclusive();
        else if ((i & 0xffffffc0) == 0xf57ff040)
            std::atomic_thread_fence(std::memory_order_seq_cst);
        else if ((i & 0xfc10f000) == 0xf410f000)
            return; // preload
        else if (!neon(i))
            a.unsupported("unconditional");
    } else if ((i & 0xffffff0) == 0x12fff10 || (i & 0xffffff0) == 0x12fff30) {
        u32 v = r(m);
        if (i & 32)
            w(14, u32(a.pc));
        bx(v);
    } else if ((i & 0xf000000) == 0xf000000)
        svc(i);
    else if ((i & 0xc000000) == 0xc000000) {
        if (!coprocessor(i))
            a.unsupported("coprocessor");
    } else if ((i & 0xe000000) == 0x8000000) {
        multi(s, n, i & 65535, up, pre, wr);
    } else if ((i & 0xfb00000) == 0x3000000) {
        w(d, ((i >> 22 & 1) ? r(d) & 65535 : 0) | (((n << 12) | (i & 4095)) << ((i >> 22 & 1) * 16)));
    } else if ((i & 0xfffff00) == 0x320f000)
        return;
    else if ((i & 0xfff0ff0) == 0x16f0f10)
        w(d, std::countl_zero(r(m)));
    else if ((i & 0xff3fff0) == 0x120f000)
        writeFlags(n, r(m));
    else if ((i & 0xfff0fff) == 0x10f0000)
        w(d, ps & 0xf80f03dfu);
    else if ((i & 0xf8000f0) == 0x1800090) {
        unsigned sz = 1u << (((i >> 21) + 2) & 3);
        exclusive(s, sz, n, s ? d : m, (s ? d : m) + 1, d);
    } else if ((i & 0xf900ff0) == 0x1000050)
        qadd(d, r(m), r(n), i & (1 << 22), wr);
    else if ((i & 0xf900090) == 0x1000080) {
        unsigned op = i >> 21 & 3;
        unsigned kind = ((i >> 4) & 2) | ((i >> 6) & 1);
        if (op == 1)
            dsp(3, kind & 1, n, (i & 32) ? 15 : d, r(m), r(b));
        else
            dsp(1, kind | (op == 2 ? 8 : 0), n, op == 3 ? 15 : d, r(m), r(b));
    } else if ((i & 0xff000f0) == 0x0400090) {
        u64 v = u64(r(m)) * r(b) + r(d) + r(n);
        w(d, u32(v));
        w(n, u32(v >> 32));
    } else if ((i & 0xfc000f0) == 0x0000090) {
        w(n, r(m) * r(b) + (wr ? r(d) : 0));
        if (s)
            nz(r(n));
    } else if ((i & 0xff000f0) == 0x0600090)
        w(n, r(d) - r(m) * r(b));
    else if ((i & 0xf8000f0) == 0x0800090) {
        u64 v = (i & (1 << 22)) ? u64(i64(i32(r(m))) * i32(r(b))) : u64(r(m)) * r(b);
        if (wr)
            v += (u64(r(n)) << 32) | r(d);
        w(n, u32(v >> 32));
        w(d, u32(v));
        if (s)
            ps = (ps & ~(N | Z)) | (u32(v >> 32) & N) | (v ? 0 : Z);
    } else if ((i & 0xe000090) == 0x90) {
        u32 off = (i & (1 << 22)) ? (b << 4) | m : r(m);
        u32 next = r(n) + (up ? off : 0u - off), addr = pre ? next : r(n);
        unsigned kind = i >> 5 & 3;
        if (!kind)
            a.unsupported("extra transfer");
        if (!s && kind >= 2) {
            if (d >= 14)
                a.unsupported("register pair");
            if (!mem(kind == 2, d, addr) || !mem(kind == 2, d + 1, addr + 4))
                return;
        } else if (!mem(s, d, addr, kind == 2 ? 1 : 2, kind >= 2))
            return;
        if (wr || !pre)
            w(n, next);
    } else if ((i & 0xe000010) == 0x6000010) {
        if ((i & 0xfb003f0) == 0x6800070)
            w(d, pairBytes(n, r(m), i >> 10 & 3, i & (1 << 22)));
        else if ((i & 0xfb00ff0) == 0x6a00f30)
            sat(d, r(m), n, i & (1 << 22), true);
        else if ((i & 0xfa00030) == 0x6a00010)
            sat(d, shift(r(m), i >> 5 & 2, i >> 7 & 31, false), i >> 16 & 31, i & (1 << 22), false);
        else if ((i & 0xff00ff0) == 0x6800fb0)
            selectBytes(d, r(n), r(m));
        else if ((i & 0xf800f10) == 0x6000f10 && ((i >> 20) & 3) &&
                 (((i >> 5) & 3) == 0 || ((i >> 5) & 3) == 3))
            parallel(d, r(n), r(m), i & 32, (i & 128) ? 8 : 16, (i >> 20 & 7) - 1);
        else if ((i & 0xfa00070) == 0x7a00050)
            bitfield((i >> 21 & 2), d, m, (i >> 7) & 31, i >> 16 & 31);
        else if ((i & 0xfe00070) == 0x7c00010)
            bitfield(1, d, m, (i >> 7) & 31, i >> 16 & 31);
        else if ((i & 0xff00ff0) == 0x6b00f30 || (i & 0xff00ff0) == 0x6f00f30 ||
                 (i & 0xff00ff0) == 0x6b00fb0 || (i & 0xff00ff0) == 0x6f00fb0)
            w(d, rev(r(m), ((i >> 21) & 2) | ((i >> 7) & 1)));
        else if ((i & 0xf8003f0) == 0x6800070 && (i & (1 << 21))) {
            u32 v = std::rotr(r(m), int(i >> 10 & 3) * 8);
            w(d, (n == 15 ? 0 : r(n)) + ext(v, ((i >> 21) & 2) | ((~i >> 20) & 1)));
        } else if ((i & 0xfb00090) == 0x7000010)
            dsp((i & 64) ? 4 : 2, ((i >> 5) & 1) | ((i >> 19) & 8), n, d, r(m), r(b));
        else if ((i & 0xff00010) == 0x7500010)
            dsp((i & 64) ? 6 : 5, (i >> 5) & 1, n, d, r(m), r(b));
        else if ((i & 0xff000f0) == 0x7800010)
            dsp(7, 0, n, d, r(m), r(b));
        else if ((i & 0xfd0f0f0) == 0x710f010)
            w(n, divide(r(m), r(b), wr));
        else
            a.unsupported("media");
    } else if (i & (1 << 26)) {
        u32 off = imm ? shift(r(m), i >> 5 & 3, i >> 7 & 31, false) : i & 4095;
        u32 next = r(n) + (up ? off : 0u - off);
        if (!mem(s, d, pre ? next : r(n), (i & (1 << 22)) ? 1 : 4))
            return;
        if (wr || !pre)
            w(n, next);
    } else {
        unsigned op = i >> 21 & 15;
        if (op >= 8 && op <= 11 && !s)
            a.unsupported("miscellaneous");
        bool logical = s && (op < 2 || op == 8 || op == 9 || op >= 12);
        u32 v;
        if (imm) {
            v = std::rotr(i & 255, int(b) * 2);
            if (logical && b)
                carry(v >> 31);
        } else
            v = shift(r(m), i >> 5 & 3, (i & 16) ? r(b) & 255 : i >> 7 & 31, logical, i & 16);
        alu(op, d, r(n), v, s);
    }
}

void Arm32::thumb32(u32 i) {
    unsigned h = i >> 16, n = h & 15, d = i >> 8 & 15, t = i >> 12 & 15, m = i & 15;
    bool s = h & 16;
    unsigned shiftBy = ((i >> 10) & 28) | ((i >> 6) & 3);
    u32 imm = ((h & 1024) << 1) | ((t & 7) << 8) | (i & 255);
    if ((h & 0xff00) == 0xef00 || (h & 0xff00) == 0xff00 || (h & 0xff10) == 0xf900) {
        u32 armOp = (h >> 8) == 0xf9 ? 0xf4000000 | (i & 0xffffff)
                                     : 0xf2000000 | ((i >> 4) & 0x1000000) | (i & 0xffffff);
        if (!neon(armOp))
            a.unsupported("NEON");
    } else if ((h & 0xfc00) == 0xec00) {
        if (!coprocessor(i))
            a.unsupported("coprocessor");
    } else if ((h & 0xfe00) == 0xe800) {
        if ((h & 0xffe0) == 0xe840)
            exclusive(s, 4, n, t, 0, d, (i & 255) * 4);
        else if ((i & 0xfff0ffe0) == 0xe8d0f000) {
            unsigned bytes = (i & 16) ? 2 : 1;
            u64 v;
            if (a.load(r(n) + bytes * r(m), bytes, v))
                a.pc = ip + 2 * u32(v);
        } else if ((h & 0xffe0) == 0xe8c0) {
            unsigned type = i >> 4 & 15;
            if (type >= 8 && type <= 10) {
                if (!s)
                    std::atomic_thread_fence(std::memory_order_release);
                mem(s, t, r(n), 1u << (type & 3));
                if (s)
                    std::atomic_thread_fence(std::memory_order_acquire);
            } else if (type & 4)
                exclusive(s, 1u << (type & 3), n, t, d, m);
            else
                a.unsupported("exclusive");
        } else if (h & 64) {
            u32 base = n == 15 ? ip & ~3u : r(n), off = (i & 255) * 4;
            u32 next = base + ((h & 128) ? off : 0u - off);
            u32 addr = (h & 256) ? next : base;
            if (!mem(s, t, addr) || !mem(s, d, addr + 4))
                return;
            if (h & 32)
                w(n, next);
        } else
            multi(s, n, i & 65535, h & 128, h & 256, h & 32);
    } else if ((h & 0xf800) == 0xf000 && (i & 0x8000)) {
        if ((i & 0xffffff00) == 0xf3af8000)
            return;
        if ((i & 0xffffff00) == 0xf3bf8f00) {
            if ((i & 240) == 0x20)
                a.clearExclusive();
            else
                std::atomic_thread_fence(std::memory_order_seq_cst);
            return;
        }
        if ((i & 0xfff0f3ff) == 0xf3808000) {
            writeFlags(d, r(n));
            return;
        }
        if ((i & 0xfffff0ff) == 0xf3ef8000) {
            w(d, ps & 0xf80f03dfu);
            return;
        }
        u32 sign = (h >> 10) & 1, j1 = (i >> 13) & 1, j2 = (i >> 11) & 1;
        u32 disp = (i & 2047) * 2;
        if ((i & 0x5000) == 0) {
            unsigned cond = h >> 6 & 15;
            if (cond >= 14)
                a.unsupported("system");
            disp |= sign << 20 | j2 << 19 | j1 << 18 | (h & 63) << 12;
            if (a.cond(cond))
                a.pc = ip + u32(Arm64::sign(disp, 21));
        } else {
            disp |= sign << 24 | (j1 ^ sign ^ 1) << 23 | (j2 ^ sign ^ 1) << 22 | (h & 1023) << 12;
            bool interwork = !(i & 4096);
            u32 target = (interwork ? (ip & ~3u) : ip) + u32(Arm64::sign(disp, 25));
            if (i & 16384)
                w(14, u32(a.pc) | 1);
            if (interwork)
                bx(target & ~3u);
            else
                a.pc = target;
        }
    } else if ((h & 0xfa00) == 0xf200) {
        switch (h & 0xfbF0) {
            case 0xf300:
            case 0xf320:
            case 0xf380:
            case 0xf3a0: {
                bool pair = (h & 32) && !shiftBy;
                sat(d, pair ? r(n) : shift(r(n), (h & 32) ? 2 : 0, shiftBy, false), i & 31, h & 128,
                    pair);
                break;
            }
            case 0xf240:
                w(d, (n << 12) | imm);
                break;
            case 0xf2c0:
                w(d, (r(d) & 65535) | ((n << 12 | imm) << 16));
                break;
            case 0xf200:
            case 0xf2a0:
                w(d, (n == 15 ? ip & ~3u : r(n)) + ((h & 128) ? 0u - imm : imm));
                break;
            case 0xf340:
            case 0xf360:
            case 0xf3c0:
                bitfield((h & 128) ? 2 : (h >> 5) & 1, d, n, shiftBy, i & 31);
                break;
            default:
                a.unsupported("immediate");
        }
    } else if ((h & 0xfe00) == 0xea00 || (h & 0xfa00) == 0xf000) {
        unsigned op = h >> 5 & 15;
        bool logic = op <= 4;
        u32 v;
        if ((h & 0xfe00) == 0xea00)
            v = shift(r(m), i >> 4 & 3, shiftBy, s && logic);
        else if (imm < 1024) {
            constexpr u32 factor[] = {1, 0x10001, 0x1000100, 0x1010101};
            v = (imm & 255) * factor[imm >> 8];
        } else {
            v = std::rotr(128u | (imm & 127), int(imm >> 7));
            if (s && logic)
                carry(v >> 31);
        }
        if (op == 6 && (h & 0xfe00) == 0xea00) {
            w(d, (i & 32) ? (r(n) & 0xffff0000) | (v & 65535) : (r(n) & 65535) | (v & 0xffff0000));
            return;
        }
        constexpr unsigned ops[] = {0, 14, 12, 12, 1, 16, 16, 16, 4, 16, 5, 6, 16, 2, 3, 16};
        unsigned code = ops[op];
        if (code == 16)
            a.unsupported("arithmetic");
        if (op == 3)
            v = ~v;
        if (n == 15 && (op == 2 || op == 3))
            code = 13;
        if (s && d == 15) {
            if (op == 0)
                code = 8;
            else if (op == 4)
                code = 9;
            else if (op == 8)
                code = 11;
            else if (op == 13)
                code = 10;
            else
                a.unsupported("comparison");
        }
        alu(code, d, r(n), v, s);
    } else if ((h & 0xfe00) == 0xf800) {
        unsigned size = 1u << ((h >> 5) & 3);
        if (size > 4)
            a.unsupported("transfer width");
        if (t == 15 && size < 4)
            return; // PLD/PLI
        u32 base = n == 15 ? ip & ~3u : r(n);
        u32 addr = base, next = base;
        bool update = false;
        if (h & 128)
            addr += i & 4095;
        else if (n == 15)
            addr -= i & 4095;
        else if (i & 2048) {
            next = base + ((i & 512) ? i & 255 : 0u - (i & 255));
            if (i & 1024)
                addr = next;
            update = i & 256;
        } else
            addr += r(m) << (i >> 4 & 3);
        if (mem(s, t, addr, size, h & 256) && update)
            w(n, next);
    } else if ((h & 0xff00) == 0xfa00) {
        unsigned op = (h >> 4) & 15, kind = (i >> 4) & 15;
        if (op < 8 && !kind) {
            u32 v = shift(r(n), op >> 1, r(m) & 255, s, true);
            if (s)
                nz(v);
            w(d, v);
        } else if ((op == 2 || op == 3) && (kind & 12) == 8)
            w(d, pairBytes(n, r(m), kind & 3, op & 1));
        else if (op == 8 && (kind & 12) == 8)
            qadd(d, r(m), r(n), kind & 1, kind & 2);
        else if (op == 10 && kind == 8)
            selectBytes(d, r(n), r(m));
        else if ((op & 10) == 8 && kind < 8 && (kind & 3) != 3)
            parallel(d, r(n), r(m), op & 4, (op & 1) ? 16 : 8, kind);
        else if (op == 11 && kind == 8)
            w(d, std::countl_zero(r(m)));
        else if (op == 9 && (kind & 12) == 8)
            w(d, rev(r(m), kind & 3));
        else if ((op < 2 || op == 4 || op == 5) && (kind & 12) == 8) {
            u32 v = ext(std::rotr(r(m), 8 * int(kind & 3)), ((op & 1) << 1) | (op >> 2));
            w(d, v + (n == 15 ? 0 : r(n)));
        } else
            a.unsupported("register");
    } else if ((h & 0xff00) == 0xfb00) {
        unsigned op = (h >> 4) & 15, kind = (i >> 4) & 15;
        if (!op && kind < 2) {
            u32 v = r(n) * r(m), acc = t == 15 ? 0 : r(t);
            w(d, kind ? acc - v : acc + v);
        } else if (op > 0 && op <= 7 && kind < (op == 1 ? 4 : 2))
            dsp(op, kind, d, t, r(n), r(m));
        else if (op == 12 && (kind & 12) == 8)
            dsp(1, kind, d, t, r(n), r(m));
        else if ((op == 12 || op == 13) && (kind & 14) == 12)
            dsp(op == 12 ? 2 : 4, kind, d, t, r(n), r(m));
        else if (op == 14 && kind == 6) {
            u64 v = u64(r(n)) * r(m) + r(t) + r(d);
            w(t, u32(v));
            w(d, u32(v >> 32));
        } else if ((op == 9 || op == 11) && kind == 15)
            w(d, divide(r(n), r(m), op == 11));
        else if ((op & 9) == 8 && !kind) {
            u64 v = (op & 2) ? u64(r(n)) * r(m) : u64(i64(i32(r(n))) * i32(r(m)));
            if (op & 4)
                v += (u64(r(d)) << 32) | r(t);
            w(t, u32(v));
            w(d, u32(v >> 32));
        } else
            a.unsupported("multiply");
    } else
        a.unsupported("instruction");
}

bool Arm32::coprocessor(u32 i) {
    i &= 0x0fffffff;
    unsigned t = i >> 12 & 15;
    if ((i & 0x0fff0fdf) == 0x0e1d0f50) {
        w(t, u32(a.tpidr[(i >> 5) & 1]));
        return true;
    }
    if ((i & 0x0fff0fff) == 0x0e0d0f50) {
        a.tpidr[0] = r(t);
        return true;
    }
    if ((i & 0x0ff00fef) == 0x0c500f0e) {
        u64 value = a.m.ticks;
        w(t, u32(value));
        w(i >> 16 & 15, u32(value >> 32));
        return true;
    }
    unsigned n = i >> 16 & 15, m = i & 15;
    bool toCpu = i & (1 << 20), dbl = i & 256;
    if (((i >> 9) & 7) != 5)
        return false;
    unsigned vd = dbl ? t | ((i >> 18) & 16) : (t * 2) | ((i >> 22) & 1);
    unsigned vm = dbl ? m | ((i >> 1) & 16) : m * 2 | ((i >> 5) & 1);
    if ((i & 0x0fe00ed0) == 0x0c400a10) {
        if (!dbl && vm == 31)
            return false;
        if (toCpu) {
            u64 v = dbl ? dr(vm) : sr(vm) | (u64(sr(vm + 1)) << 32);
            w(t, u32(v));
            w(n, u32(v >> 32));
        } else if (dbl)
            dr(vm) = r(t) | (u64(r(n)) << 32);
        else {
            sr(vm, r(t));
            sr(vm + 1, r(n));
        }
        return true;
    }
    if ((i & 0x0e000000) == 0x0c000000) {
        bool pre = i & (1 << 24), up = i & (1 << 23), update = i & (1 << 21);
        unsigned bytes = (i & 255) * 4, unit = dbl ? 8 : 4;
        u32 base = n == 15 ? ip & ~3u : r(n), next = base + (up ? bytes : 0u - bytes);
        bool single = pre && !update;
        unsigned count = single ? 1 : bytes / unit;
        if (!count || vd + count > 32)
            return false;
        u32 address = pre ? next : base;
        for (unsigned j = vd; j < vd + count; ++j, address += unit) {
            if (toCpu) {
                u64 v;
                if (!a.load(address, unit, v))
                    return true;
                if (dbl)
                    dr(j) = v;
                else
                    sr(j, u32(v));
            } else if (!a.store(address, unit, dbl ? dr(j) : sr(j)))
                return true;
        }
        if (update)
            w(n, next);
        return true;
    }
    if ((i & 0x0f000010) == 0x0e000000)
        return dbl ? fp<double>(i) : fp<float>(i);
    if ((i & 0x0fef0fff) == 0x0ee10a10) {
        if (toCpu) {
            if (t == 15)
                ps = (ps & ~Arm64::NZCV) | (a.fpsr & Arm64::NZCV);
            else
                w(t, a.fpsr | a.fpcr);
        } else {
            a.fpcr = r(t) & 0x07c09f00;
            a.fpsr = r(t) & 0xf800009f;
        }
        return true;
    }
    if ((i & 0x0fe00f7f) == 0x0e000a10) {
        unsigned sn = n * 2 + ((i >> 7) & 1);
        if (toCpu)
            w(t, sr(sn));
        else
            sr(sn, r(t));
        return true;
    }
    if ((i & 0x0f000f1f) == 0x0e000b10) {
        unsigned dn = n | ((i >> 3) & 16);
        if (!toCpu && (i & (1 << 23))) {
            unsigned width = (i & (1 << 22)) ? 8 : (i & 32) ? 16 : 32;
            u64 v = (r(t) & Arm64::mask(width)) * (UINT64_MAX / Arm64::mask(width));
            dr(dn) = v;
            if (i & (1 << 21)) {
                if (dn & 1)
                    return false;
                dr(dn + 1) = v;
            }
        } else {
            unsigned lane = ((i >> 19) & 12) | ((i >> 5) & 3);
            unsigned width = (lane & 8) ? 8 : (lane & 1) ? 16 : 32;
            unsigned pos = width == 8 ? lane & 7 : width == 16 ? (lane >> 1) & 3 : (lane >> 2) & 1;
            u64 mask = Arm64::mask(width), v = (dr(dn) >> (width * pos)) & mask;
            if (toCpu)
                w(t, u32(width == 32 || (i & (1 << 23)) ? v : Arm64::sign(v, width)));
            else
                dr(dn) = (dr(dn) & ~(mask << (width * pos))) | ((r(t) & mask) << (width * pos));
        }
        return true;
    }
    return false;
}

template <typename T> bool Arm32::fp(u32 i) {
    constexpr bool wide = sizeof(T) == 8;
    using Bits = std::conditional_t<wide, u64, u32>;
    unsigned d = (i >> 12) & 15, n = (i >> 16) & 15, m = i & 15;
    unsigned dd = d | ((i >> 18) & 16), dn = n | ((i >> 3) & 16), dm = m | ((i >> 1) & 16);
    unsigned sd = d * 2 + ((i >> 22) & 1), sn = n * 2 + ((i >> 7) & 1), sm = m * 2 + ((i >> 5) & 1);
    T x = std::bit_cast<T>(Bits(wide ? dr(dn) : sr(sn)));
    T y = std::bit_cast<T>(Bits(wide ? dr(dm) : sr(sm)));
    T v = std::bit_cast<T>(Bits(wide ? dr(dd) : sr(sd)));
    bool neg = i & 64, bit = i & 128;
    switch ((i >> 20) & 11) {
        case 0:
            v = neg ? v - x * y : v + x * y;
            break;
        case 1:
            v = neg ? -v + x * y : -v - x * y;
            break;
        case 2:
            v = neg ? -x * y : x * y;
            break;
        case 3:
            v = neg ? x - y : x + y;
            break;
        case 8:
            v = x / y;
            break;
        case 9:
            v = std::fma(neg ? x : -x, y, -v);
            break;
        case 10:
            v = std::fma(neg ? -x : x, y, v);
            break;
        case 11:
            if (!neg) {
                unsigned imm = (n << 4) | m;
                v = std::ldexp(T(16 + (imm & 15)), int(((imm >> 4) & 7) ^ 4) - 7);
                if (imm & 128)
                    v = -v;
            } else if (n == 0)
                v = bit ? std::abs(y) : y;
            else if (n == 1)
                v = bit ? std::sqrt(y) : -y;
            else if (n == 4 || n == 5) {
                if (n == 5)
                    y = 0;
                u32 flags = (std::isnan(v) || std::isnan(y)) ? C | V : v < y ? N : v == y ? Z | C : C;
                a.fpsr = (a.fpsr & ~Arm64::NZCV) | flags;
                return true;
            } else if (n == 7) {
                if (wide)
                    sr(sd, std::bit_cast<u32>(float(y)));
                else
                    dr(dd) = std::bit_cast<u64>(double(y));
                return true;
            } else if (n == 8)
                v = bit ? T(i32(sr(sm))) : T(sr(sm));
            else if (n == 10 || n == 11 || n == 14 || n == 15) {
                // In-place VCVT between floating point and signed/unsigned
                // fixed point. The Vm bits encode the scale, not a source.
                const unsigned width = bit ? 32 : 16;
                if (sm >= width)
                    return false;
                const int frac = int(width - sm);
                const bool uns = n & 1;
                if (n & 4) {
                    double f = std::isnan(v) ? 0. : std::trunc(std::ldexp(double(v), frac));
                    double bound = std::ldexp(1., int(width) - int(!uns));
                    i64 value = i64(std::clamp(f, uns ? 0. : -bound, bound - 1.));
                    if (wide)
                        dr(dd) = u64(value);
                    else
                        sr(sd, u32(value));
                    return true;
                }
                u64 raw = (wide ? dr(dd) : sr(sd)) & Arm64::mask(width);
                v = std::ldexp(T(uns ? i64(raw) : i64(Arm64::sign(raw, width))), -frac);
            } else if (n == 12 || n == 13) {
                double f = std::isnan(y) ? 0 : bit ? std::trunc(double(y)) : std::nearbyint(double(y));
                sr(sd, n == 12 ? u32(std::clamp(f, 0., 4294967295.))
                               : u32(i32(std::clamp(f, -2147483648., 2147483647.))));
                return true;
            } else
                return false;
            break;
        default:
            return false;
    }
    if (wide)
        dr(dd) = std::bit_cast<Bits>(v);
    else
        sr(sd, u32(std::bit_cast<Bits>(v)));
    return true;
}

bool Arm32::neon(u32 i) {
    unsigned vd = ((i >> 12) & 15) | ((i >> 18) & 16), n = i >> 16 & 15, m = i & 15;
    if ((i & 0xff000000) == 0xf4000000) {
        unsigned kind = (i >> 8) & 15;
        bool load = i & (1 << 21);
        u32 addr = r(n);
        if (i & (1 << 23)) {
            unsigned width = 1u << (kind >> 2);
            if (kind >= 12)
                width = 1u << ((i >> 6) & 3);
            unsigned count = (kind & 3) + 1;
            unsigned step = (kind >= 12 ? (i & 32) : width > 1 && (i & (width == 2 ? 32 : 64))) ? 2 : 1;
            bool both = kind == 12 && (i & 32);
            if (vd + (count - 1) * step + unsigned(both) >= 32 || width > 8)
                return false;
            unsigned shift = kind >= 12 ? 0 : ((i >> 5) & 7) / width * width * 8;
            u64 mask = Arm64::mask(8 * width);
            for (unsigned j = 0; j < count; ++j, addr += width) {
                auto& v = dr(vd + j * step);
                if (load) {
                    u64 part;
                    if (!a.load(addr, width, part))
                        return true;
                    v = kind >= 12 ? part * (UINT64_MAX / mask)
                                   : (v & ~(mask << shift)) | (part << shift);
                    if (both)
                        dr(vd + 1) = v;
                } else if (!a.store(addr, width, v >> shift))
                    return true;
            }
        } else if (kind == 0 || kind == 1 || kind == 3 || kind == 4 || kind == 5 ||
                   kind == 8 || kind == 9) {
            // Multiple interleaved structures (VLD2/3/4 and VST2/3/4).
            // Type 3 holds two 128-bit streams: Dd,Dd+1 and Dd+2,Dd+3.
            unsigned fields = kind < 2 ? 4 : kind == 4 || kind == 5 ? 3 : 2;
            unsigned groups = kind == 3 ? 2 : 1;
            unsigned stride = (kind & 1) ? 2 : 1;
            unsigned width = 1u << ((i >> 6) & 3), align = (i >> 4) & 3;
            if (width == 8 || n == 15 || vd + (fields - 1) * stride + groups > 32 ||
                (fields == 3 && align > 1) || (fields == 2 && groups == 1 && align == 3))
                return false;
            // Stage loads until the last access succeeds, including a possible
            // page fault in the second half. Write back the base only on success.
            u64 parts[4]{};
            for (unsigned group = 0; group < groups; ++group)
                for (unsigned shift = 0; shift < 64; shift += 8 * width)
                    for (unsigned field = 0; field < fields; ++field, addr += width) {
                        if (load) {
                            u64 part;
                            if (!a.load(addr, width, part))
                                return true;
                            parts[group * fields + field] |= part << shift;
                        } else if (!a.store(addr, width, dr(vd + group + field * stride) >> shift))
                            return true;
                    }
            if (load)
                for (unsigned group = 0; group < groups; ++group)
                    for (unsigned field = 0; field < fields; ++field)
                        dr(vd + group + field * stride) = parts[group * fields + field];
        } else {
            unsigned count = kind == 7 ? 1 : kind == 10 ? 2 : kind == 6 ? 3 : kind == 2 ? 4 : 0;
            if (!count || vd + count > 32)
                return false;
            for (unsigned j = 0; j < count; ++j, addr += 8) {
                if (load) {
                    u64 part;
                    if (!a.load(addr, 8, part))
                        return true;
                    dr(vd + j) = part;
                } else if (!a.store(addr, 8, dr(vd + j)))
                    return true;
            }
        }
        if (m != 15)
            w(n, m == 13 ? addr : r(n) + r(m));
        return true;
    }
    if ((i & 0xfe000000) != 0xf2000000)
        return false;
    unsigned vn = n | ((i >> 3) & 16), vm = m | ((i >> 1) & 16);
    bool q = i & 64, u = i & (1 << 24);
    if (q && (vd & 1) && (i & 0x01b00c10) != 0x01b00800)
        return false;
    if ((i & 0x00b80090) == 0x00800010) {
        unsigned imm = (unsigned(u) << 7) | ((n & 7) << 4) | m, mode = (i >> 8) & 15;
        bool inv = i & 32;
        u64 v;
        if (mode < 8)
            v = (u64(imm) << ((mode >> 1) * 8)) * 0x100000001ULL;
        else if (mode < 12)
            v = (u64(imm) << ((mode & 2) * 4)) * 0x1000100010001ULL;
        else if (mode < 14) {
            unsigned shift = mode == 12 ? 8 : 16;
            v = ((u64(imm) << shift) | Arm64::mask(shift)) * 0x100000001ULL;
        } else if (mode == 14 && !inv)
            v = imm * 0x101010101010101ULL;
        else if (mode == 14) {
            v = 0;
            inv = false;
            for (unsigned j = 0; j < 8; ++j)
                if (imm & (1u << j))
                    v |= u64(255) << (8 * j);
        } else {
            float f = std::ldexp(float(16 + (imm & 15)), int(((imm >> 4) & 7) ^ 4) - 7);
            v = u64(std::bit_cast<u32>((imm & 128) ? -f : f)) * 0x100000001ULL;
        }
        for (unsigned j = 0; j <= unsigned(q); ++j) {
            auto& dest = dr(vd + j);
            if ((mode & 1) && mode < 12)
                dest = inv ? dest & ~v : dest | v;
            else
                dest = inv ? ~v : v;
        }
        return true;
    }
    if (!(i & (1 << 23)) && (i & 0xf10) == 0x110) {
        for (unsigned j = 0; j <= unsigned(q); ++j) {
            u64 x = dr(vn + j), y = dr(vm + j);
            auto& z = dr(vd + j);
            switch (((i >> 20) & 3) | (u << 2)) {
                case 0:
                    z = x & y;
                    break;
                case 1:
                    z = x & ~y;
                    break;
                case 2:
                    z = x | y;
                    break;
                case 3:
                    z = x | ~y;
                    break;
                case 4:
                    z = x ^ y;
                    break;
                case 5:
                    z = (z & x) | (~z & y);
                    break;
                case 6:
                    z = (z & ~y) | (x & y);
                    break;
                case 7:
                    z = (z & y) | (x & ~y);
                    break;
            }
        }
        return true;
    }
    // A32 packs D registers in pairs. Reuse the A64 lane helpers on
    // scratch registers, preserving the complete kernel FP context.
    auto lanes = [&](u32 op, unsigned left, unsigned right, bool wideDest) {
        using Reg = Arm64::Vec;
        auto read = [&](unsigned d) { return Reg{dr(d), d < 31 ? dr(d + 1) : 0}; };
        struct Scratch {
            Reg* p;
            Reg old[3];
            ~Scratch() { std::copy_n(old, 3, p); }
        } save{a.vec + 16, {a.vec[16], a.vec[17], a.vec[18]}};
        a.vec[16] = read(vd);
        a.vec[17] = read(left);
        a.vec[18] = read(right);
        a.vector(op | (17 << 5) | 16);
        dr(vd) = a.vec[16].lo;
        if (wideDest)
            dr(vd + 1) = a.vec[16].hi;
    };
    unsigned size = (i >> 20) & 3, op = (i >> 8) & 15;
    u32 qu = (u32(q) << 30) | (u32(u) << 29);
    if (!(i & (1 << 23))) {
        if (q && ((vn | vm) & 1))
            return false;
        lanes(0x0e200400 | qu | (size << 22) | (18 << 16) | (op << 12) | ((i & 16) << 7), vn, vm, q);
        return true;
    }
    if (i & 16) {
        unsigned immediate = ((i >> 16) & 63) | ((i >> 1) & 64);
        if (immediate < 8)
            return false;
        bool wide = op == 10 || (q && op != 8 && op != 9);
        if (wide && (vd & 1))
            return false;
        u32 rounding = (op == 8 || op == 9) ? (q ? 2048 : 0) : op == 15 ? 2048 : 0;
        if (op == 8 || op == 9)
            qu &= ~(1u << 30);
        lanes(0x0f000400 | qu | (immediate << 16) | (op << 12) | rounding, vm, 0, wide);
        return true;
    }
    if (size < 3 && !q) {
        bool wide = op != 4 && op != 6;
        if (wide && (vd & 1))
            return false;
        lanes(0x0e200000 | qu | (size << 22) | (18 << 16) | (op << 12), vn, vm, wide);
        return true;
    }
    if (size == 3 && !u) {
        if (op >= (q ? 16 : 8))
            return false;
        lanes(0x2e000000 | (u32(q) << 30) | (18 << 16) | (op << 11), vn, vm, q);
        return true;
    }
    if (size == 3 && u) {
        if (op == 12 && (n & 7)) {
            unsigned width = 8u << std::countr_zero(n);
            u64 mask = Arm64::mask(width);
            u64 v = ((dr(vm) >> ((n >> 1) * 8 & ~(width - 1))) & mask) * (UINT64_MAX / mask);
            dr(vd) = v;
            if (q)
                dr(vd + 1) = v;
            return true;
        }
        unsigned kind = (n & 3) * 32 + op * 2 + ((i >> 7) & 1);
        u32 shape = ((n >> 2) << 22) | (u32(q) << 30);
        unsigned bits = 8u << (n >> 2), bytes = bits / 8, count = q ? 16 : 8;
        if (op >= 8 && op < 12) {
            if (vn + op - 8 >= 32)
                return false;
            u64 result = 0;
            for (unsigned k = 0; k < 64; k += 8) {
                unsigned pos = (dr(vm) >> k) & 255;
                u64 v = pos < (op - 7) * 8 ? dr(vn + pos / 8) >> ((pos & 7) * 8) : q ? dr(vd) >> k : 0;
                result |= (v & 255) << k;
            }
            dr(vd) = result;
        } else if (kind <= 2) {
            unsigned block = 8u >> kind;
            if (bytes >= block)
                return false;
            for (unsigned j = 0; j <= unsigned(q); ++j) {
                u64 v = dr(vm + j), out = 0;
                for (unsigned k = 0; k < 8; k++)
                    out |= ((v >> (8 * (k ^ (block - bytes)))) & 255) << (8 * k);
                dr(vd + j) = out;
            }
        } else if ((kind & ~1u) == 4 || (kind & ~1u) == 8 || (kind & ~1u) == 12) {
            // VPADDL, VCLS/VCLZ, VPADAL. Bit 7 selects the unsigned operation.
            if (bits > 32 || (q && (vm & 1)))
                return false;
            lanes(0x0e200800 | shape | (op << 12) | ((kind & 1) << 29), vm, 0, q);
        } else if (kind >= 64 && kind <= 67) {
            if (q && (vm & 1))
                return false;
            u8 old[32]{}, out[32]{};
            auto source = [&](unsigned pos) { return (pos < count ? vd : vm) + (pos % count) / 8; };
            for (unsigned j = 0; j < count * 2; j++)
                old[j] = u8(dr(source(j)) >> (8 * (j & 7)));
            unsigned len = count / bytes;
            for (unsigned j = 0; j < 2 * len; j++) {
                unsigned from;
                if (kind == 64)
                    from = j ^ len;
                else if (kind == 65)
                    from = (j % len & ~1u) + (j & 1) * len + j / len;
                else if (kind == 66)
                    from = 2 * (j % len) + j / len;
                else
                    from = (j & 1) * len + j / 2;
                std::copy_n(old + from * bytes, bytes, out + j * bytes);
            }
            for (unsigned j = 0; j < count * 2; j += 8)
                dr(source(j)) = le64(out + j);
        } else if (kind == 70 && bits <= 32 && !(vd & 1)) {
            u64 src = dr(vm);
            dr(vd) = dr(vd + 1) = 0;
            for (unsigned j = 0; j < 64 / bits; j++)
                dr(vd + j * bits / 32) |= ((src >> (j * bits)) & Arm64::mask(bits))
                                          << (bits + 2 * (j * bits % 32));
        } else if (kind == 10) {
            for (unsigned j = 0; j <= unsigned(q); j++) {
                u64 src = dr(vm + j), z = 0;
                for (unsigned k = 0; k < 64; k += 8)
                    z |= u64(std::popcount(u8(src >> k))) << k;
                dr(vd + j) = z;
            }
        } else if (kind == 11) {
            for (unsigned j = 0; j <= unsigned(q); j++)
                dr(vd + j) = ~dr(vm + j);
        } else if (kind >= 32 && kind <= 39 && kind != 37) {
            for (unsigned j = 0; j <= unsigned(q); j++) {
                u64 src = dr(vm + j), z = 0;
                for (unsigned k = 0; k < 64; k += bits) {
                    i64 v = Arm64::sign(src >> k, bits);
                    u64 part = kind == 39   ? 0 - u64(v)
                               : kind == 38 ? (v < 0 ? 0 - u64(v) : u64(v))
                                            : 0 - u64(kind == 32   ? v > 0
                                                      : kind == 33 ? v >= 0
                                                      : kind == 34 ? v == 0
                                                      : kind == 35 ? v <= 0
                                                                   : v < 0);
                    z |= (part & Arm64::mask(bits)) << k;
                }
                dr(vd + j) = z;
            }
        } else if (kind >= 108 && kind <= 111 && bits == 32) {
            // VCVT.F32.{S,U}32 and VCVT.{S,U}32.F32 use the same lanes as A64.
            if (q && (vm & 1))
                return false;
            lanes((kind < 110 ? 0x0e21d800 : 0x0ea1b800) | (u32(q) << 30) | ((kind & 1) << 29),
                  vm, 0, q);
        } else if (kind == 68 && !q)
            lanes(0x0e212800 | shape, vm, 0, false);
        else
            return false;
        return true;
    }
    return false;
}
} // namespace layer

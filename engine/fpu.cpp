#include "vm.h"
#include <cmath>
#include <numbers>

namespace layer {
namespace {
double unpack80(u64 bits, u16 field) {
    int exp = field & 32767;
    double d = exp == 32767 ? (bits == (1ULL << 63) ? INFINITY : NAN)
                            : std::ldexp(double(bits), std::max(exp, 1) - 16383 - 63);
    return field & 0x8000 ? -d : d;
}

std::pair<u64, u16> pack80(double x) {
    u16 s = std::signbit(x) ? 0x8000 : 0;
    if (x == 0)
        return {0, s};
    if (!std::isfinite(x))
        return {std::isnan(x) ? 0xc000000000000000ULL : 0x8000000000000000ULL, u16(32767 | s)};
    int exp = 0;
    double f = std::frexp(std::abs(x), &exp);
    return {u64(std::ldexp(f, 64)), u16(s | (exp + 16382))};
}
} // namespace

void Machine::saveFp(const Operand& o, bool restore) {
    u32 a = o.offset;
    int s = o.seg;
    if (restore) {
        fpuControl = data(s, a, 2);
        fpuStatus = data(s, a + 2, 2);
        fpTag = data(s, a + 4, 1);
        mxcsr = data(s, a + 24, 4);
        mmActive = false;
    } else {
        put(s, a, 2, fpuControl);
        put(s, a + 2, 2, fpuStatus);
        put(s, a + 4, 1, fpTag);
        put(s, a + 24, 4, mxcsr);
        put(s, a + 28, 4, 0xffff);
    }
    for (int i = 0; i < 8; i++) {
        int reg = ((fpuStatus >> 11) + i) & 7;
        u32 x = a + 32 + 16 * i;
        if (restore) {
            u64 raw = u64(data(s, x, 4)) | (u64(data(s, x + 4, 4)) << 32);
            auto se = data(s, x + 8, 2);
            st[reg] = unpack80(raw, se);
            mm[i].put<u64>(0, raw);
            if (fpTag == 255 && se == 65535)
                mmActive = true;
        } else {
            auto [raw, se] = pack80(st[reg]);
            if (mmActive) {
                raw = mm[i].get<u64>();
                se = 65535;
            }
            put(s, x, 4, u32(raw));
            put(s, x + 4, 4, u32(raw >> 32));
            put(s, x + 8, 2, se);
        }
    }
}

namespace {
template <class Load, class Write, class Compare, class Test, class SetAx>
void x87(u8 code, u8 m, bool memory, bool wide, u16& fpuStatus, u16& fpuControl, u8& fpTag,
         std::array<double, 8>& st, Load at, Write put, Compare setComparison, Test test, SetAx setAx) {
    const int f = (m >> 3) & 7;
    const int top = (fpuStatus >> 11) & 7;
    auto& x = st[top];
    auto& y = st[(top + (m & 7)) & 7];
    auto& second = st[(top + 1) & 7];
    auto position = [&](int i) { fpuStatus = (fpuStatus & ~0x3800) | ((i & 7) << 11); };
    auto stackPush = [&](double d) {
        int dest = (top + 7) & 7;
        position(dest);
        st[dest] = d;
        fpTag |= 1 << dest;
    };
    auto stackPop = [&]() {
        int i = (fpuStatus >> 11) & 7;
        fpTag &= ~(1 << i);
        position(i + 1);
    };
    auto roundFp = [&](double v) {
        switch ((fpuControl >> 10) & 3) {
            case 1:
                return std::floor(v);
            case 2:
                return std::ceil(v);
            case 3:
                return std::trunc(v);
            default:
                return std::nearbyint(v);
        }
    };
    auto compare = [&](double a, double b, bool integer = false) {
        bool unordered = std::isunordered(a, b);
        if (integer) {
            setComparison(unordered || a == b, unordered || a < b, unordered);
        } else {
            fpuStatus &= ~0x4500;
            if (unordered)
                fpuStatus |= 0x4500;
            else if (a == b)
                fpuStatus |= 0x4000;
            else if (a < b)
                fpuStatus |= 0x100;
        }
    };
    auto arithmetic = [&](double& lhs, double rhs, bool rev) {
        switch (f) {
            case 0:
                lhs += rhs;
                break;
            case 1:
                lhs *= rhs;
                break;
            case 2:
            case 3:
                compare(lhs, rhs);
                break;
            case 4:
                lhs = rev ? rhs - lhs : lhs - rhs;
                break;
            case 5:
                lhs = rev ? lhs - rhs : rhs - lhs;
                break;
            case 6:
                lhs = rev ? rhs / lhs : lhs / rhs;
                break;
            case 7:
                lhs = rev ? lhs / rhs : rhs / lhs;
                break;
        }
    };
    if (memory) {

        auto load64 = [&]() { return u64(at(0)) | (u64(at(4)) << 32); };
        auto store64 = [&](u64 raw) {
            put(0, 4, u32(raw));
            put(4, 4, u32(raw >> 32));
        };
        if (!(code & 1)) {
            double d = code == 0xd8   ? double(std::bit_cast<float>(at(0)))
                       : code == 0xdc ? std::bit_cast<double>(load64())
                       : code == 0xda ? double(i32(at(0)))
                                      : double(i16(at(0, 2)));
            arithmetic(x, d, false);
            if (f == 3)
                stackPop();
            return;
        }
        if (code == 0xd9 && f == 5) {
            fpuControl = at(0, 2);
            return;
        }
        if (code == 0xd9 && f == 7) {
            put(0, 2, fpuControl);
            return;
        }
        if (code == 0xdd && f == 7) {
            put(0, 2, fpuStatus);
            return;
        }
        if ((code == 0xdd || code == 0xd9) && (f == 4 || f == 6)) {
            const int pitch = wide ? 4 : 2;
            if (f == 4) {
                fpuControl = at(0, 2);
                fpuStatus = at(pitch, 2);
            } else {
                for (int i = 0; i < 7; i++)
                    put(i * pitch, pitch, i == 0 ? fpuControl : i == 1 ? fpuStatus : i == 2 ? 65535 : 0);
                if (code == 0xdd) {
                    fpuStatus = 0;
                    fpuControl = 0x37f;
                    fpTag = 0;
                }
            }
            return;
        }
        if (f == 0) {
            if (code == 0xd9)
                stackPush(std::bit_cast<float>(at(0)));
            if (code == 0xdd)
                stackPush(std::bit_cast<double>(load64()));
            if (code == 0xdb)
                stackPush(i32(at(0)));
            if (code == 0xdf)
                stackPush(i16(at(0, 2)));
            return;
        }
        if (code == 0xdb && f == 5) {
            stackPush(unpack80(load64(), at(8, 2)));
            return;
        }
        if (code == 0xdb && f == 7) {
            auto [raw, se] = pack80(x);
            store64(raw);
            put(8, 2, se);
            stackPop();
            return;
        }
        if (code == 0xdf && f == 5) {
            stackPush(double(i64(load64())));
            return;
        }
        if (f == 1 || f == 2 || f == 3 || (code == 0xdf && f == 7)) {
            if (code == 0xd9 && f != 1)
                put(0, 4, std::bit_cast<u32>(float(x)));
            else if (code == 0xdd && f != 1)
                store64(std::bit_cast<u64>(x));
            else {
                double rounded = f == 1 ? std::trunc(x) : roundFp(x);
                i64 v = (rounded >= -0x1p63 && rounded < 0x1p63) ? i64(rounded) : INT64_MIN;
                if (code == 0xdd || f == 7)
                    store64(u64(v));
                else
                    put(0, code == 0xdb ? 4 : 2, u32(v));
            }
            if (f != 2)
                stackPop();
            return;
        }
    } else {
        if (code == 0xdb && m == 0xe3) {
            fpuControl = 0x37f;
            fpuStatus = 0;
            fpTag = 0;
            return;
        }
        if (code == 0xdb && m == 0xe2) {
            fpuStatus &= ~0xff;
            return;
        }
        if (code == 0xdf && m == 0xe0) {
            setAx(fpuStatus);
            return;
        }
        if (code == 0xd8 || code == 0xdc || code == 0xde) {
            if (code == 0xde && m == 0xd9) {
                compare(x, second);
                stackPop();
                stackPop();
                return;
            }
            if (code == 0xd8)
                arithmetic(x, y, false);
            else
                arithmetic(y, x, true);
            if (code == 0xde || f == 3)
                stackPop();
            return;
        }
        if (code == 0xda && m == 0xe9) {
            compare(x, second);
            stackPop();
            stackPop();
            return;
        }
        if ((code == 0xdb || code == 0xdf) && (f == 5 || f == 6)) {
            compare(x, y, true);
            if (code == 0xdf)
                stackPop();
            return;
        }
        if ((code == 0xda || code == 0xdb) && f < 4) {
            const int cc[] = {2, 4, 6, 10};
            if (test(cc[f] + (code & 1)))
                x = y;
            return;
        }
        if (code == 0xdd) {
            if (!f) {
                fpTag &= ~(1 << ((top + (m & 7)) & 7));
                return;
            }
            if (f == 2 || f == 3) {
                y = x;
                if (f == 3)
                    stackPop();
                return;
            }
            if (f == 4 || f == 5) {
                compare(x, y);
                if (f == 5)
                    stackPop();
                return;
            }
        }
        if (code == 0xd9) {
            if (f == 0) {
                stackPush(y);
                return;
            }
            if (f == 1) {
                std::swap(x, y);
                return;
            }
            if (m >= 0xe8 && m <= 0xee) {
                static constexpr double constants[] = {1,
                                                       std::numbers::log2e * std::numbers::ln10,
                                                       std::numbers::log2e,
                                                       std::numbers::pi,
                                                       std::numbers::log10e * std::numbers::ln2,
                                                       std::numbers::ln2,
                                                       0};
                stackPush(constants[m - 0xe8]);
                return;
            }
            switch (m) {
                case 0xd0:
                    return;
                case 0xe0:
                    x = -x;
                    return;
                case 0xe1:
                    x = std::abs(x);
                    return;
                case 0xe4:
                    compare(x, 0);
                    return;
                case 0xf0:
                    x = std::exp2(x) - 1;
                    return;
                case 0xf1:
                    second *= std::log2(x);
                    stackPop();
                    return;
                case 0xf2:
                    x = std::tan(x);
                    stackPush(1);
                    return;
                case 0xf3:
                    second = std::atan2(second, x);
                    stackPop();
                    return;
                case 0xf5:
                    x = std::remainder(x, second);
                    fpuStatus &= ~0x400;
                    return;
                case 0xf6:
                    position(top - 1);
                    return;
                case 0xf7:
                    position(top + 1);
                    return;
                case 0xf8:
                    x = std::fmod(x, second);
                    fpuStatus &= ~0x400;
                    return;
                case 0xf9:
                    second *= std::log2(1 + x);
                    stackPop();
                    return;
                case 0xfa:
                    x = std::sqrt(x);
                    return;
                case 0xfb: {
                    double a = x;
                    x = std::sin(x);
                    stackPush(std::cos(a));
                    return;
                }
                case 0xfc:
                    x = roundFp(x);
                    return;
                case 0xfd:
                    x *= std::exp2(std::trunc(second));
                    return;
                case 0xfe:
                    x = std::sin(x);
                    return;
                case 0xff:
                    x = std::cos(x);
                    return;
            }
        }
    }
    throw Fault{6};
}
} // namespace

void Machine::floating(u8 code, const Prefix& p) {
    if (cr0 & 12)
        throw Fault{7};
    u8 m = next();
    auto o = decode(m, p);
    if (code == 0xdb && m == 0xe3)
        mmActive = false;
    x87(
            code, m, o.reg < 0, p.op32, fpuStatus, fpuControl, fpTag, st,
            [&](u32 add, int n = 4) { return data(o.seg, o.offset + add, n); },
            [&](u32 add, int n, u32 v) { put(o.seg, o.offset + add, n, v); },
            [&](bool eq, bool lt, bool unordered) {
                flags &= ~mathFlags;
                flag(ZF, eq);
                flag(CF, lt);
                flag(PF, unordered);
            },
            [&](int cc) { return test(cc); }, [&](u16 v) { set(AX, 2, v); });
}

void LongCpu::floating(u8 code, Pref& p) {
    if (cr0 & 12)
        throw Fault{7};
    u8 m = byte();
    auto o = decode(m, p);
    if (code == 0xdb && m == 0xe3)
        mmActive = false;
    x87(
            code, m, o.k < 0, !p.opsize, fsw, fcw, tags, fp,
            [&](u32 add, int n = 4) { return u32(mem(o.addr + add, n)); },
            [&](u32 add, int n, u32 v) { store(o.addr + add, n, v); },
            [&](bool eq, bool lt, bool unordered) {
                flags &= ~u64(mathFlags);
                flag(ZF, eq);
                flag(CF, lt);
                flag(PF, unordered);
            },
            [&](int cc) { return test(cc); }, [&](u16 v) { putreg(AX, 2, v); });
}

void LongCpu::xstate(u64 a, bool restore) {
    if(!wideVectors() || !(cr4&(1u<<18)))throw Fault{6};
    if(cr0&8)throw Fault{7};
    if(a&63)throw Fault{13,0};
    unsigned requested = unsigned(q[AX]&xcr0);
    u64 bits=mem(a+512,8);
    if(restore && ((bits&~xcr0) || mem(a+520,8)))throw Fault{13,0};
    unsigned present=restore?requested&unsigned(bits):requested;
    // Validate all pages before changing the running thread's register file.
    // Keep the software-owned bytes of Linux signal frames (464..511) intact.
    if(present&1){translate(a,!restore);translate(a+159,!restore);}
    if(present&2){translate(a+24,!restore);translate(a+415,!restore);}
    if(present&4){translate(a+576,!restore);translate(a+831,!restore);}
    if(!restore)translate(a+512,true);
    if(restore && (requested&~present&1)) {
        fcw=0x37f;fsw=tags=0;mmActive=false;fp.fill(0);
        for(auto& v:mm)v={};
    }
    if(restore && (requested&~present&2)){
        mxcsr=0x1f80;
        for(auto& v:xmm)v={};
    }
    fx(a,restore,present);
    if(requested&4){
        for(int i=0;i<16;i++){
            Arg slot{-1,a+576+i*16};
            if(restore)ymmHigh[i]=(present&4)?vread(slot):Xmm{};
            else vwrite(slot,ymmHigh[i]);
        }
    }
    if(!restore)store(a+512,8,bits|requested);
}

void LongCpu::fx(u64 a, bool restore, unsigned mask) {
    if ((mask&1) && restore) {
        fcw = mem(a, 2);
        fsw = mem(a + 2, 2);
        tags = mem(a + 4, 1);
        mmActive = false;
    } else if(mask&1) {
        for (int i = 0; i < 24; i += 8)
            store(a + i, 8, 0);
        store(a, 2, fcw);
        store(a + 2, 2, fsw);
        store(a + 4, 1, tags);
    }
    if((mask&2) && restore)
        mxcsr=mem(a+24,4);
    else if((mask&6) && !restore){
        store(a + 24, 4, mxcsr);
        store(a + 28, 4, 0xffff);
    }
    if(mask&1)for (int i = 0; i < 8; i++) {
        int idx = ((fsw >> 11) + i) & 7;
        u64 at = a + 32 + 16 * i;
        if (restore) {
            u64 raw = mem(at, 8);
            u16 se = mem(at + 8, 2);
            fp[idx] = unpack80(raw, se);
            mm[i].put<u64>(0, raw);
            if (tags == 255 && se == 65535)
                mmActive = true;
        } else {
            auto [raw, se] = pack80(fp[idx]);
            if (mmActive) {
                raw = mm[i].get<u64>();
                se = 65535;
            }
            store(at, 8, raw);
            store(at + 8, 2, se);
        }
    }
    if(mask&2)for (int i = 0; i < 16; i++) {
        Arg o{-1, a + 160 + 16 * i};
        if (restore)
            xmm[i] = vread(o);
        else
            vwrite(o, xmm[i]);
    }
}
} // namespace layer

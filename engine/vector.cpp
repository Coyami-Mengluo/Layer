#include "vm.h"
#include <bit>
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
    return op == 0x38 || op == 0x3a || (op >= 0x10 && op <= 0x17) || (op >= 0x28 && op <= 0x2f) ||
           (op >= 0x50 && op <= 0x7f) || (op >= 0xc2 && op <= 0xc6) || (op >= 0xd0 && op <= 0xfe);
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
    void packed(u8 map, u8 op, u8 imm);
    void immediateOp(u8 op, u8 imm);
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
    const bool packed = op == 0x38 || op == 0x3a;
    const u8 sub = packed ? next() : 0;
    u8 m = next();
    auto o = decode(m, p);
    u32 a = o.reg < 0 ? seg[o.seg].base + o.offset : 0;
    bool mmx = (packed || mmxOpcode(op)) && !p.repeat && p.op32 == seg[CS].big();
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
    if (packed)
        sse.packed(op, sub, op == 0x3a ? next() : 0);
    else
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
    const bool packed = op == 0x38 || op == 0x3a;
    const u8 sub = packed ? byte() : 0;
#ifdef LAYER_CPU_PROFILE
    if(meter && packed)meter->opcode(op==0x38?2:3,p.pp(),sub);
#endif
    u8 m = byte();
    bool extra = op == 0x3a || hasImmediate(op);
    auto o = decode(m, p, extra);
    bool mmx = (packed || mmxOpcode(op)) && !p.rep && !p.opsize;
    if (mmx && ((p.reg(m) > 7 && op != 0xd7 && op != 0xc5) ||
                (o.k > 7 && op != 0x6e && op != 0x7e && op != 0xc4)))
        throw Fault{6};
    if (mmx && p.reg(m) > 7)
        throw Fault{6};
    SseOperation sse{
            bus,           this,          mmx ? mm : xmm, o.k, o.addr, p.reg(m), (p.rex & 8) ? 8 : 4,
            p.rep == 0xf3, p.rep == 0xf2, p.opsize,       mmx, flags,  mxcsr};
    if (packed)
        sse.packed(op, sub, extra ? byte() : 0);
    else
        sse.execute(op, m, extra ? byte() : 0);
    flags = sse.flags;
    if (mmx) {
        mmActive = true;
        tags = 255;
        fsw &= ~0x3800;
    }
}

void LongCpu::vex(u8 escape,Pref& p){
    if (!wideVectors() || p.rex || p.rep || p.opsize || compat32) throw Fault{6};
    const bool brief=escape==0xc5;
    const u8 lead=byte(),ctrl=brief?lead:byte();
    const int map=brief?1:lead&31, pp=ctrl&3;
    const int src=(u8(~ctrl)>>3)&15;
    const bool wide=ctrl&4;
    p.rex=((u8(~lead)>>5)&(brief?4:7))|(!brief && (ctrl&128)?8:0);
    const int n=p.size();
    rex=true;
    u8 op=byte();
#ifdef LAYER_CPU_PROFILE
    if(meter && map>=1 && map<=3)meter->opcode(4+map,pp,op);
#endif
    if(map==2 && op==0xf2 && !pp && !wide) { // ANDN
        u8 m=byte();
        auto value=~reg(src,n)&read(decode(m,p),n);
        putreg(p.reg(m),n,value);
        flags&=~mathFlags;
        flag(ZF,!value);
        flag(SF,(value>>(n*8-1))&1);
        return;
    }
    if(map==3 && op==0xf0 && pp==3 && !wide && !src){ // RORX
        u8 m=byte();
        auto value=read(decode(m,p,1),n);
        int shift=byte();
        putreg(p.reg(m),n,n==8?std::rotr(value,shift):std::rotr(u32(value),shift));
        return;
    }
    if(!(cr4&(1u<<18)) || (xcr0&6)!=6 || (cr0&4))throw Fault{6};
    if(cr0&8)throw Fault{7};
    if(map==1 && op==0x77 && !pp && !src){
        for(auto& v:ymmHigh)v={};
        if(wide)for(auto& v:xmm)v={};
        return;
    }
    const bool shift=map==1 && op>=0x71 && op<=0x73;
    const bool immediate=map==3 || shift || (map==1 && op==0x70);
    u8 m=byte();
    int dst=p.reg(m);
    Arg o=decode(m,p,immediate);
    const u8 imm=immediate?byte():0;
    auto high=[&](){return o.k>=0?ymmHigh[o.k]:vread({-1,o.addr+16});};
    auto put=[&](Xmm lo,Xmm hi,bool both){
        if(o.k>=0){
            xmm[o.k]=lo;
            ymmHigh[o.k]=both?hi:Xmm{};
        } else {
            if((o.addr&4095)>4096u-(both?32u:16u))translate(o.addr+(both?31:15),true);
            vwrite(o,lo);
            if(both)vwrite({-1,o.addr+16},hi);
        }
    };
    if(map==1 && !src && (((op==0x6f || op==0x7f) && (pp==1 || pp==2)) ||
        ((op==0x10 || op==0x11 || op==0x28 || op==0x29) && pp<=1))){
        if(o.k<0 && ((op==0x6f || op==0x7f)?pp==1:op>=0x28) && (o.addr&(wide?31:15)))
            throw Fault{13,0};
        if(op==0x7f || op==0x11 || op==0x29)put(xmm[dst],ymmHigh[dst],wide);
        else {
            auto lo=vread(o);
            auto hi=wide?high():Xmm{};
            xmm[dst]=lo;ymmHigh[dst]=hi;
        }
        return;
    }
    if(map==3 && pp==1 && wide && (op==0x38 || op==0x18)){
        auto lane=vread(o);
        xmm[dst]=imm&1?xmm[src]:lane;
        ymmHigh[dst]=imm&1?lane:ymmHigh[src];
        return;
    }
    if(map==3 && pp==1 && wide && (op==0x39 || op==0x19) && !src){
        put(imm&1?ymmHigh[dst]:xmm[dst],{},false);
        return;
    }
    if(map==1 && pp==1 && !wide && !src && (op==0x6e || op==0x7e)){
        if(op==0x6e){
            Xmm word{};
            word.put<u64>(0,read(o,n));xmm[dst]=word;ymmHigh[dst]={};
        }else write(o,n,xmm[dst].get<u64>());
        return;
    }
    // Reuse the legacy lane operations without aliasing the architectural
    // destination. A page fault on the second lane must restart both.
    bool packed=pp==1 && ((map==2 && op==0) || (map==3 && op==0x0f));
    bool binary=map==1 && ((pp==1 && ((op>=0x60 && op<=0x6d) ||
        (op>=0x70 && op<=0x76) || op==0xd4 || op==0xdb || op==0xdf ||
        op==0xeb || op==0xef || (op>=0xf8 && op<=0xfe))) ||
        (pp<=1 && op>=0x54 && op<=0x57));
    if(!packed && !binary)throw Fault{6};
    auto lane=[&](Xmm a,Xmm b){
        Xmm pair[]={a,b};
        SseOperation s{bus,this,pair,1,0,0,n,false,false,pp==1,false,flags,mxcsr};
        if(packed)s.packed(map==2?0x38:0x3a,op,imm);
        else s.execute(op,m,imm);
        return pair[shift?1:0];
    };
    if(shift)dst=src;
    Xmm lo=lane(xmm[src],vread(o));
    Xmm hi=wide?lane(ymmHigh[src],high()):Xmm{};
    xmm[dst]=lo;
    ymmHigh[dst]=hi;
}

void SseOperation::immediateOp(u8 op, u8 imm) {
    Xmm& a = xmm[k];
    if (op >= 8 && op <= 11) {
        const bool scalar = op & 2;
        const bool dbl = op & 1;
        int mode = (imm & 4 ? (mxcsr >> 13) : imm) & 3;
        auto roundValue = [mode](auto x) {
            if (mode == 1)
                return std::floor(x);
            if (mode == 2)
                return std::ceil(x);
            if (mode == 3)
                return std::trunc(x);
            return std::nearbyint(x);
        };
        Xmm b = vread(!scalar ? 16 : dbl ? 8 : 4);
        if (dbl) {
            for (int i = 0; i < (scalar ? 1 : 2); ++i)
                a.put<double>(i, roundValue(b.get<double>(i)));
        } else {
            for (int i = 0; i < (scalar ? 1 : 4); ++i)
                a.put<float>(i, roundValue(b.get<float>(i)));
        }
        return;
    }
    if (op >= 0x0c && op <= 0x0e) {
        const int size = op == 0x0c ? 4 : op == 0x0d ? 8 : 2;
        const auto b = vread();
        for (int i = 0; i < 16; ++i)
            if (imm & (1 << (i / size)))
                a.b[i] = b.b[i];
        return;
    }
    if (op >= 0x14 && op <= 0x17) {
        // PEXTRB/W/D/Q and EXTRACTPS. Register results narrower than
        // a dword are zero extended, memory writes retain their exact size.
        const int size = op == 0x14 ? 1 : op == 0x15 ? 2 : op == 0x16 ? width : 4;
        const int off = (imm & (16 / size - 1)) * size;
        u64 value = 0;
        std::memcpy(&value, a.b.data() + off, size);
        write(rm >= 0 ? std::max(4, size) : size, value);
        return;
    }
    if (op == 0x20 || op == 0x22) {
        const int size = op == 0x20 ? 1 : width;
        const int off = (imm & (16 / size - 1)) * size;
        u64 value = read(rm >= 0 ? std::max(4, size) : size);
        std::memcpy(a.b.data() + off, &value, size);
        return;
    }
    if (op == 0x21) {
        auto b = vread(4);
        a.put<u32>((imm >> 4) & 3, b.get<u32>(rm >= 0 ? imm >> 6 : 0));
        for (int i = 0; i < 4; i++)
            if (imm & (1 << i))
                a.put<u32>(i, 0);
        return;
    }
    if (op == 0x40 || op == 0x41) {
        auto b = vread();
        if (op == 0x40) {
            float terms[4]{};
            for (int i = 0; i < 4; i++)
                if (imm & (16 << i))
                    terms[i] = a.get<float>(i) * b.get<float>(i);
            float sum = (terms[0] + terms[1]) + (terms[2] + terms[3]);
            for (int i = 0; i < 4; i++)
                a.put<float>(i, (imm & (1 << i)) ? sum : 0);
        } else {
            double sum = 0;
            for (int i = 0; i < 2; i++)
                if (imm & (16 << i))
                    sum += a.get<double>(i) * b.get<double>(i);
            for (int i = 0; i < 2; i++)
                a.put<double>(i, (imm & (1 << i)) ? sum : 0);
        }
        return;
    }
    if (op == 0x42) {
        Xmm b = vread(), out{};
        for (int i = 0; i < 8; ++i) {
            int sum = 0;
            for (int j = 0; j < 4; ++j)
                sum += std::abs(a.b[(imm & 4) + i + j] - b.b[(imm & 3) * 4 + j]);
            out.put<u16>(i, sum);
        }
        a = out;
        return;
    }
    throw Fault{6};
}

// SSSE3 has both MMX and XMM forms. Read both inputs before committing
// the result so an aliased destination is handled like separate operands.
void SseOperation::packed(u8 map, u8 op, u8 imm) {
    // CRC32C uses the integer register file with a zero-extended result.
    if (map == 0x38 && f2 && !f3 && (op == 0xf0 || op == 0xf1)) {
        int size = op == 0xf0 ? 1 : width == 8 ? 8 : p66 ? 2 : 4;
        u64 data = read(size);
        u32 crc = u32(reg(k, 4));
        for (int i = 0; i < size; ++i) {
            crc ^= u8(data);
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78U : 0U);
            data >>= 8;
        }
        putreg(k, 4, crc);
        return;
    }
    if (f2 || f3)
        throw Fault{6};
    const int bytes = mmx ? 8 : 16;
    Xmm& a = xmm[k];
    Xmm out{};
    if (map == 0x3a) {
        if (op != 0x0f && !mmx)
            return immediateOp(op, imm);
        if (op != 0x0f)
            throw Fault{6};
        Xmm b = vread();
        for (int i = 0; i < bytes; ++i) {
            int pos = imm + i;
            if (pos < bytes)
                out.b[i] = b.b[pos];
            else if (pos < 2 * bytes)
                out.b[i] = a.b[pos - bytes];
        }
        a = out;
        return;
    }
    if (mmx && op > 11 && (op < 0x1c || op > 0x1e))
        throw Fault{6};
    // PMOVSX / PMOVZX: use only the low source bytes, which may end
    // at the last byte of a readable page.
    if ((op & 0xe0) == 0x20 && (op & 15) <= 5) {
        int idx = op & 15;
        int from = idx <= 2 ? 1 : idx <= 4 ? 2 : 4;
        int to = idx == 0 ? 2 : idx == 1 || idx == 3 ? 4 : 8;
        int total = 16 / to * from;
        Xmm src{};
        if (total == 2 && rm < 0)
            src.put<u16>(0, u16(read(2)));
        else
            src = vread(total);
        for (int i = 0; i < 16 / to; i++) {
            u64 value = 0;
            std::memcpy(&value, src.b.data() + from * i, from);
            if (!(op & 16) && (value & (1ULL << (from * 8 - 1))))
                value |= ~0ULL << (8 * from);
            std::memcpy(out.b.data() + to * i, &value, to);
        }
        a = out;
        return;
    }
    Xmm b = vread();
    switch (op) {
        case 0:
            for (int i = 0; i < bytes; i++)
                out.b[i] = b.b[i] & 128 ? 0 : a.b[b.b[i] & (bytes - 1)];
            break;
        case 1:
        case 2:
        case 3:
        case 5:
        case 6:
        case 7: {
            int width = (op & 3) == 2 ? 4 : 2;
            int half = bytes / (width * 2);
            for (int i = 0; i < 2 * half; i++) {
                auto& src = i < half ? a : b;
                int lo = (i % half) * 2;
                if (width == 4) {
                    u32 x = src.get<u32>(lo), y = src.get<u32>(lo + 1);
                    out.put<u32>(i, op & 4 ? x - y : x + y);
                } else {
                    int x = src.get<i16>(lo), y = src.get<i16>(lo + 1);
                    int v = op & 4 ? x - y : x + y;
                    out.put<i16>(i, (op & 3) == 3 ? clampLane<i16>(v) : i16(v));
                }
            }
            break;
        }
        case 4:
            for (int i = 0; i < bytes / 2; i++)
                out.put<i16>(i, clampLane<i16>(a.b[2 * i] * b.get<i8>(2 * i) +
                                               a.b[2 * i + 1] * b.get<i8>(2 * i + 1)));
            break;
        case 8:
        case 9:
        case 10:
        case 0x1c:
        case 0x1d:
        case 0x1e: {
            auto sign = [op](auto x, auto y) -> i64 {
                const i64 value = op >= 0x1c ? y : x;
                return y < 0 ? -value : y ? value : 0;
            };
            out = op == 8 || op == 0x1c   ? combine<i8>(a, b, sign)
                  : op == 9 || op == 0x1d ? combine<i16>(a, b, sign)
                                          : combine<i32>(a, b, sign);
            break;
        }
        case 11:
            out = combine<i16>(a, b, [](i16 x, i16 y) { return (i32(x) * y + 0x4000) >> 15; });
            break;
        case 0x17: {
            if (mmx)
                throw Fault{6};
            u32 hit = 0, missing = 0;
            for (int i = 0; i < 16; i++) {
                hit |= a.b[i] & b.b[i];
                missing |= ~a.b[i] & b.b[i];
            }
            flags = (flags & ~u64(mathFlags)) | (hit ? 0 : ZF) | (missing ? 0 : CF);
            return;
        }
        case 0x10:
        case 0x14:
        case 0x15: {
            int size = op == 0x10 ? 1 : op == 0x14 ? 4 : 8;
            for (int i = 0; i < 16; i++)
                out.b[i] = (xmm[0].b[i | (size - 1)] & 128) ? b.b[i] : a.b[i];
            break;
        }
        case 0x28:
            for (int i = 0; i < 2; ++i)
                out.put<i64>(i, i64(a.get<i32>(i * 2)) * b.get<i32>(i * 2));
            break;
        case 0x2a:
            if (rm >= 0)
                throw Fault{6};
            out = b;
            break;
        case 0x2b:
            out = pack<u16, i32>(a, b);
            break;
        case 0x38:
        case 0x39:
        case 0x3a:
        case 0x3b:
        case 0x3c:
        case 0x3d:
        case 0x3e:
        case 0x3f: {
            auto choose = [op](auto x, auto y) { return op & 4 ? std::max(x, y) : std::min(x, y); };
            switch (op & 3) {
                case 0:
                    out = combine<i8>(a, b, choose);
                    break;
                case 1:
                    out = combine<i32>(a, b, choose);
                    break;
                case 2:
                    out = combine<u16>(a, b, choose);
                    break;
                case 3:
                    out = combine<u32>(a, b, choose);
                    break;
            }
            break;
        }
        case 0x41: {
            int index = 0;
            for (int i = 1; i < 8; i++)
                if (b.get<u16>(i) < b.get<u16>(index))
                    index = i;
            out.put<u16>(0, b.get<u16>(index));
            out.put<u16>(1, u16(index));
            break;
        }
        case 0x29:
        case 0x37:
            if (mmx)
                throw Fault{6};
            out = combine<i64>(a, b,
                               [op](i64 x, i64 y) { return (op == 0x29 ? x == y : x > y) ? -1 : 0; });
            break;
        case 0x40:
            if (mmx)
                throw Fault{6};
            out = combine<u32>(a, b, [](u32 x, u32 y) { return x * y; });
            break;
        default:
            throw Fault{6};
    }
    a = out;
}

void SseOperation::execute(u8 op, u8 m, u8 imm8) {
    bool immediate = hasImmediate(op);
    bool scalar = f2 || f3, dbl = f2 || p66;
    Xmm& a = xmm[k];
    const int length = f3 ? 4 : f2 ? 8 : 16;
    const int bytes = mmx ? 8 : 16;
    int rounding = (mxcsr >> 13) & 3;
    if (rm < 0 && (address & 15) &&
        (op == 0x28 || op == 0x29 || (p66 && (op == 0x6f || op == 0x7f))))
        throw Fault{13, 0};
    switch (op) {
        case 0x7c:   // HADDPS, HADDPD
        case 0x7d:   // HSUBPS, HSUBPD
        case 0xd0: { // ADDSUBPS, ADDSUBPD
            if (!(f2 ^ p66) || f3)
                throw Fault{6};
            const Xmm b = vread(16);
            auto calc = [&]<class T>() {
                Xmm out{};
                constexpr int lanes = 16 / sizeof(T);
                for (int i = 0; i < lanes; ++i) {
                    const Xmm& src = i < lanes / 2 ? a : b;
                    int j = (i * 2) % lanes;
                    T left = op == 0xd0 ? a.get<T>(i) : src.get<T>(j);
                    T right = op == 0xd0 ? b.get<T>(i) : src.get<T>(j + 1);
                    bool add = op == 0xd0 ? (i & 1) : op == 0x7c;
                    out.put<T>(i, add ? left + right : left - right);
                }
                return out;
            };
            a = p66 ? calc.operator()<double>() : calc.operator()<float>();
            return;
        }
        case 0xf0:
            if (!f2 || rm >= 0)
                throw Fault{6};
            a = vread(16);
            return;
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

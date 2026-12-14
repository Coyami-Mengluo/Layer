#include "vm.h"
#include <climits>
#include <iomanip>
#include <sstream>

namespace layer {
Machine::Machine(unsigned mib) : storage(mib), ram(storage.view()) {
    resetTranslations();
}

std::string Machine::status() const {
    if (arm)
        return arm->status();
    if (cluster)
        return cluster->status();
    if (longCpu)
        return longCpu->status();
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(4) << seg[CS].selector << ":" << std::setw(8) << ip
        << " flags=" << flags << " cr0=" << cr0 << " cr3=" << cr3 << " cr4=" << cr4 << " regs";
    for (auto i : r)
        out << " " << std::setw(8) << i;
    out << " SS=" << seg[SS].selector << " DS=" << seg[DS].selector << " ES=" << seg[ES].selector
        << " FS=" << seg[FS].selector << " GS=" << seg[GS].selector;
    out << " bytes";
    for (int i = 0; i < 12; i++) {
        try {
            out << " " << std::setw(2)
                << const_cast<Machine*>(this)->linearRead(seg[CS].base + ip + i, 1, true);
        } catch (...) {
            break;
        }
    }
    return out.str();
}

[[noreturn]] void Machine::unimplemented(const std::string& text) const {
    std::ostringstream out;
    out << text << " @ " << std::hex << seg[CS].selector << ":" << startIp;
    throw Error(out.str());
}

void Machine::resetTranslations() {
    codeTag = ~0u;
    if (!++epoch) {
        for (auto& t : tlb)
            t.epoch = 0;
        epoch = 1;
    }
}

u32 Machine::physical(u32 addr, int n) const {
    if (addr > ram.size() - n)
        return u32(ioRead(addr, n)) & mask(n);
    u32 v = 0;
    std::memcpy(&v, ram.data() + addr, n);
    return v;
}

void Machine::store(u32 addr, int n, u32 v) {
    if (addr <= ram.size() - n)
        std::memcpy(ram.data() + addr, &v, n);
    else
        ioWrite(addr, n, v);
}

u32 Machine::walk(u32 addr, bool write, bool user) {
    // Two-level legacy and three-level PAE paging, including large leaves.
    auto fault = [&](bool present) -> void {
        cr2 = addr;
        throw Fault{14, int(present) + (write ? 2 : 0) + (user ? 4 : 0)};
    };
    bool pae = cr4 & 32;
    u32 root = cr3 & 0xfffff000u;
    if (pae) {
        u32 pdpt = (cr3 & 0xffffffe0u) + ((addr >> 30) * 8);
        root = physical(pdpt, 4);
        if (!(root & 1))
            fault(false);
        root &= ~4095u;
    }
    int stride = pae ? 8 : 4;
    u32 di = pae ? ((addr >> 21) & 511) : (addr >> 22);
    u32 pd = root + di * stride, entry = physical(pd, 4);
    if (!(entry & 1))
        fault(false);
    bool writable = entry & 2, accessible = entry & 4;
    if (!(entry & 32)) {
        entry |= 32;
        store(pd, 4, entry);
    }
    u32 leaf = pd, off = pae ? 0x1fffff : 0x3fffff;
    if (!(entry & 128) || !(pae || (cr4 & 16))) {
        leaf = (entry & ~4095u) + (((addr >> 12) & (pae ? 511 : 1023)) * stride);
        entry = physical(leaf, 4);
        if (!(entry & 1))
            fault(false);
        writable = writable && (entry & 2);
        accessible = accessible && (entry & 4);
        off = 4095;
    }
    if ((user && !accessible) || (write && !writable && (user || (cr0 & 0x10000))))
        fault(true);
    u32 touched = entry | 32 | (write ? 64 : 0);
    if (touched != entry)
        store(leaf, 4, touched);
    return (entry & ~off) | (addr & off);
}

u32 Machine::translate(u32 addr, bool write, bool supervisor) {
    if (!(cr0 & 0x80000000u))
        return addr;
    bool user = !supervisor && cpl() == 3;
    u32 key = (addr >> 12) * 4 + 2 * unsigned(user) + unsigned(write);
    auto& t = tlb[key & 4095];
    if (t.tag != key || t.epoch != epoch) {
        u32 base = walk(addr, write, user) & ~4095u;
        t = {key, base, epoch};
    }
    return t.base | (addr & 4095);
}

u32 Machine::linearRead(u32 addr, int n, bool sys) {
    if ((addr & 4095u) + n <= 4096)
        return physical(translate(addr, false, sys), n);
    u32 v = 0;
    for (int i = 0; i < n; i++)
        v |= physical(translate(addr + i, false, sys), 1) << (i * 8);
    return v;
}

void Machine::linearWrite(u32 addr, int n, u32 value, bool sys) {
    if ((addr & 4095u) + n <= 4096) {
        store(translate(addr, true, sys), n, value);
        return;
    }
    (void)translate(addr + n - 1, true, sys);
    for (int i = 0; i < n; i++)
        store(translate(addr + i, true, sys), 1, value >> (i * 8));
}

// Cache the address translation, never the contents. The tag tracks
// privilege and the linear address after segmentation.
u32 Machine::fetchSlow(u32 addr, u32 tag, int n) {
    if ((addr & 4095u) + n > 4096)
        return linearRead(addr, n);
    const u32 at = translate(addr, false, false);
    const u32 page = at & ~4095u;
    if (page <= ram.size() - 4096) {
        codeTag = tag;
        codePage = ram.data() + page;
    }
    return physical(at, n);
}

u32 Machine::fetch(int n) {
    const u32 addr = seg[CS].base + ip;
    const u32 tag = (addr & ~4095u) | cpl();
    const unsigned offset = addr & 4095;
    u32 v;
    if (tag != codeTag || offset + n > 4096)
        v = fetchSlow(addr, tag, n);
    else {
        const u8* p = codePage + offset;
        v = n == 1 ? *p : n == 2 ? le16(p) : le32(p);
    }
    ip += n;
    if (!seg[CS].big())
        ip &= 0xffff;
    return v;
}

void Machine::incStack(u32 off) {
    set(SP, stack32() ? 4 : 2, r[SP] + off);
}

void Machine::push(u32 v, int n) {
    int size = stack32() ? 4 : 2;
    u32 off = (r[SP] - n) & mask(size);
    put(SS, off, n, v);
    set(SP, size, off);
}

u32 Machine::pop(int n) {
    u32 v = data(SS, get(SP, stack32() ? 4 : 2), n);
    incStack(n);
    return v;
}

Operand Machine::decode(u8 m, const Prefix& p) {
    int mod = m >> 6, k = m & 7;
    if (mod == 3)
        return {k, DS, 0};
    int s = DS;
    u32 a = 0;
    if (p.addr32) {
        if (k == 4) {
            u8 sib = next();
            int index = (sib >> 3) & 7;
            if (index != 4)
                a = r[index] << (sib >> 6);
            k = sib & 7;
        }
        if (k == 5 && mod == 0)
            a += fetch(4);
        else {
            if (k == SP || k == BP)
                s = SS;
            a += r[k];
        }
        if (mod == 1)
            a += i8(next());
        if (mod == 2)
            a += fetch(4);
    } else {
        static constexpr int base[] = {BX, BX, BP, BP, SI, DI, BP, BX};
        if (k == 6 && mod == 0)
            a = fetch(2);
        else {
            if (base[k] == BP)
                s = SS;
            a = r[base[k]];
            if (k < 4)
                a += r[(k & 1) ? DI : SI];
        }
        if (mod == 1)
            a += i8(next());
        if (mod == 2)
            a += fetch(2);
        a &= 0xffff;
    }
    return {-1, p.overrideSeg < 0 ? s : p.overrideSeg, a};
}

void Machine::szp(u32 result, int n) {
    result &= mask(n);
    flags = (flags & ~(SF | ZF | PF)) | (result & sign(n) ? SF : 0) | (result ? 0 : ZF) |
            ((std::popcount(result & 255) & 1) ? 0 : PF);
}

u32 Machine::alu(int op, u32 a, u32 b, unsigned n) {
    const u32 m = mask(n), s = sign(n), c = flags & CF;
    a &= m;
    b &= m;
    u32 v;
    flags &= ~mathFlags;
    switch (op) {
        case 0:
        case 2: {
            u64 wide = u64(a) + b + (op == 2 ? c : 0);
            v = u32(wide);
            if (wide > m)
                flags |= CF;
            if ((~(a ^ b) & (a ^ v) & s))
                flags |= OF;
            flags |= (a ^ b ^ v) & AF;
            break;
        }
        case 3:
        case 5:
        case 7: {
            u64 rhs = u64(b) + (op == 3 ? c : 0);
            v = a - u32(rhs);
            if (a < rhs)
                flags |= CF;
            if ((a ^ b) & (a ^ v) & s)
                flags |= OF;
            flags |= (a ^ b ^ v) & AF;
            break;
        }
        case 1:
            v = a | b;
            break;
        case 4:
            v = a & b;
            break;
        default:
            v = a ^ b;
            break;
    }
    szp(v, n);
    return v & m;
}

bool Machine::test(int cond) const {
    bool value = false;
    bool less = bool(flags & SF) != bool(flags & OF);
    switch ((cond & 15) >> 1) {
        case 0:
            value = flags & OF;
            break;
        case 1:
            value = flags & CF;
            break;
        case 2:
            value = flags & ZF;
            break;
        case 3:
            value = flags & (CF | ZF);
            break;
        case 4:
            value = flags & SF;
            break;
        case 5:
            value = flags & PF;
            break;
        case 6:
            value = less;
            break;
        case 7:
            value = less || bool(flags & ZF);
            break;
    }
    return value != bool(cond & 1);
}

u32 Machine::shift(int op, u32 a, unsigned count, int n) {
    count &= 31;
    if (!count)
        return a;
    u32 v = a & mask(n), s = sign(n);
    if (op < 4) {
        unsigned width = n * 8 + (op >= 2 ? 1 : 0);
        unsigned k = count % width;
        if (!k && op >= 2)
            return a;
        u64 both = v | (op >= 2 ? u64(flags & CF) << (width - 1) : 0);
        if (op & 1)
            k = width - k;
        u64 wide = (both << k) | (both >> (width - k));
        v = u32(wide) & mask(n);
        flag(CF, op >= 2 ? (wide >> (width - 1)) & 1 : (op & 1) ? bool(v & s) : bool(v & 1));
        flag(OF, bool(v & s) != ((op & 1) ? bool(v & (s >> 1)) : bool(flags & CF)));
        return v;
    }
    if (op == 4 || op == 6) {
        flag(CF, ((u64(v) << (count - 1)) & s) != 0);
        v = (v << count) & mask(n);
        flag(OF, bool(v & s) != bool(flags & CF));
    } else {
        if (op == 7)
            v = u32(signedValue(v, n));
        flag(CF, (v >> (count - 1)) & 1);
        flag(OF, op == 5 && bool(v & s));
        v = (op == 7 ? u32(i32(v) >> count) : (v >> count)) & mask(n);
    }
    szp(v, n);
    return v;
}

u32 Machine::imul(u32 a, u32 b, int n) {
    i64 wide = i64(signedValue(a, n)) * signedValue(b, n);
    flag(CF | OF, wide != signedValue(u32(wide), n));
    return u32(wide) & mask(n);
}

void Machine::multiply(u32 b, int n, bool isSigned) {
    u32 a = get(AX, n);
    u64 wide = isSigned ? u64(i64(signedValue(a, n)) * signedValue(b, n)) : u64(a) * b;
    flag(CF | OF, isSigned ? i64(wide) != signedValue(u32(wide), n) : wide > mask(n));
    if (n == 1)
        set(AX, 2, u32(wide));
    else {
        set(AX, n, u32(wide));
        set(DX, n, u32(wide >> (8 * n)));
    }
}

void Machine::divide(u32 b, int n, bool isSigned) {
    if (!b)
        throw Fault{0};
    u64 dividend = n == 1 ? get(AX, 2) : (u64(get(DX, n)) << (n * 8)) | get(AX, n);
    u32 q, rem;
    if (isSigned) {
        i64 a = n == 4 ? i64(dividend) : signedValue(u32(dividend), 2 * n);
        i64 d = signedValue(b, n);
        if (a == INT64_MIN && d == -1)
            throw Fault{0};
        i64 result = a / d;
        if (result != signedValue(u32(result), n))
            throw Fault{0};
        q = u32(result);
        rem = u32(a % d);
    } else {
        if (dividend / b > mask(n))
            throw Fault{0};
        q = u32(dividend / b);
        rem = u32(dividend % b);
    }
    set(AX, n, q);
    set(n == 1 ? 4 : DX, n, rem);
}

Segment Machine::descriptor(u16 s) {
    const u32 base = (s & 4) ? seg[LD].base : gdtr.address;
    const u32 limit = (s & 4) ? seg[LD].limit : gdtr.limit;
    const u32 off = s & 0xfff8;
    if (off + 7 > limit)
        throw Fault{13, int(s & 0xfffc)};
    u32 lo = linearRead(base + off, 4, true);
    u32 hi = linearRead(base + off + 4, 4, true);
    u32 last = (lo & 0xffff) | (hi & 0xf0000);
    if (hi & 0x800000)
        last = (last << 12) | 4095;
    return {s, (lo >> 16) | ((hi & 255) << 16) | (hi & 0xff000000), last, (hi >> 8) & 0xf0ff};
}

void Machine::loadSeg(int i, u16 s) {
    if (!protectedMode()) {
        seg[i].selector = s;
        seg[i].base = u32(s) << 4;
        return;
    }
    if (!(s & 0xfffc)) {
        if (i == CS || i == SS)
            throw Fault{13, 0};
        seg[i] = {s, 0, 0, 0};
        return;
    }
    auto d = descriptor(s);
    if (!(d.access & 128))
        throw Fault{i == SS ? 12 : 11, int(s & 0xfffc)};
    seg[i] = d;
}

void Machine::branchFar(u16 sel, u32 target, int n, bool call) {
    auto old = seg[CS].selector;
    loadSeg(CS, sel);
    if (call) {
        push(old, n);
        push(ip, n);
    }
    jump(target, n);
}

void Machine::setFlags(u32 f, int n, unsigned privilege) {
    u32 allow = 0x257fd5 & mask(n);
    if (privilege)
        allow &= ~IOPL;
    if (privilege > ((flags & IOPL) >> 12))
        allow &= ~IF;
    flags = ((flags & ~allow) | (f & allow) | 2);
}

void Machine::retFar(int n, bool restoreFlags, u16 extra) {
    auto old = cpl();
    u32 target = pop(n);
    u16 cs = u16(pop(n));
    u32 f = restoreFlags ? pop(n) : flags;
    incStack(extra);
    if (restoreFlags && n == 4 && (f & VM) && !old && protectedMode()) {
        u32 sp = pop(4);
        u16 ss = pop(4), es = pop(4), ds = pop(4), fs = pop(4), gs = pop(4);
        flags = f | 2;
        r[SP] = sp;
        for (int i = ES; i <= GS; i++)
            seg[i] = {};
        loadSeg(SS, ss);
        loadSeg(CS, cs);
        loadSeg(ES, es);
        loadSeg(DS, ds);
        loadSeg(FS, fs);
        loadSeg(GS, gs);
        ip = target & 65535;
        return;
    }
    if (protectedMode() && (cs & 3) > old) {
        u32 sp = pop(n);
        u16 ss = u16(pop(n));
        loadSeg(SS, ss);
        r[SP] = sp;
        incStack(extra);
    }
    loadSeg(CS, cs);
    jump(target, n);
    if (restoreFlags)
        setFlags(f, n, old);
}

void Machine::interrupt(int number, int code, bool software) {
    halted = false;
    if (!(cr0 & 1)) {
        u16 off = linearRead(idtr.address + number * 4, 2, true),
            s = linearRead(idtr.address + number * 4 + 2, 2, true);
        if (!(off | s))
            unimplemented("缺少中断向量 " + std::to_string(number));
        push(flags, 2);
        push(seg[CS].selector, 2);
        push(ip, 2);
        flags &= ~(IF | TF | AC);
        loadSeg(CS, s);
        ip = off;
        return;
    }
    if (u32(number) * 8 + 7 > idtr.limit)
        throw Fault{13, number * 8 + 2};
    u32 lo = linearRead(idtr.address + number * 8, 4, true),
        hi = linearRead(idtr.address + number * 8 + 4, 4, true);
    unsigned priv = cpl();
    if (!(hi & 0x8000))
        throw Fault{11, number * 8 + 2};
    if (software && priv > ((hi >> 13) & 3))
        throw Fault{13, number * 8 + 2};
    int type = (hi >> 8) & 15;
    if ((type & 6) != 6)
        unimplemented("未实现的中断门");
    int n = (type & 8) ? 4 : 2;
    u16 selector = u16(lo >> 16);
    auto desc = descriptor(selector);
    unsigned dest = (desc.access >> 5) & 3;
    u32 sp = r[SP], ss = seg[SS].selector, cs = seg[CS].selector, old = flags;
    flags &= ~(TF | NT | VM | RF);
    if (!(type & 1))
        flags &= ~IF;
    desc.selector = (selector & ~3) | dest;
    seg[CS] = desc;
    if (dest < priv) {
        u32 tss = seg[TR].base + 4 + dest * 8;
        u32 newSp = linearRead(tss, 4, true);
        u16 newSS = u16(linearRead(tss + 4, 2, true));
        loadSeg(SS, newSS);
        r[SP] = newSp;
        if (old & VM)
            for (int i : {GS, FS, DS, ES}) {
                push(seg[i].selector, n);
                seg[i] = {};
            }
        push(ss, n);
        push(sp, n);
    }
    push(old, n);
    push(cs, n);
    push(ip, n);
    if (code >= 0)
        push(u32(code), n);
    jump((lo & 65535) | (hi & 0xffff0000), n);
}

void Machine::strings(u8 op, const Prefix& p) {
    int n = (op & 1) ? (p.op32 ? 4 : 2) : 1;
    int s = p.overrideSeg < 0 ? DS : p.overrideSeg;
    int a = p.addr32 ? 4 : 2;
    u32 count = p.repeat ? get(CX, a) : 1;
    const u32 direction = (flags & DF) ? u32(-n) : u32(n);
    int left = 128;
    while (count && left--) {
        u32 src = get(SI, a), dst = get(DI, a);
        switch (op & 0xfe) {
            case 0x6c:
                put(ES, dst, n, input(u16(r[DX]), n));
                set(DI, a, dst + direction);
                break;
            case 0x6e:
                output(u16(r[DX]), data(s, src, n), n);
                set(SI, a, src + direction);
                break;
            case 0xa4:
                put(ES, dst, n, data(s, src, n));
                set(SI, a, src + direction);
                set(DI, a, dst + direction);
                break;
            case 0xa6:
                alu(7, data(s, src, n), data(ES, dst, n), n);
                set(SI, a, src + direction);
                set(DI, a, dst + direction);
                break;
            case 0xaa:
                put(ES, dst, n, get(AX, n));
                set(DI, a, dst + direction);
                break;
            case 0xac:
                set(AX, n, data(s, src, n));
                set(SI, a, src + direction);
                break;
            case 0xae:
                alu(7, get(AX, n), data(ES, dst, n), n);
                set(DI, a, dst + direction);
                break;
        }
        --count;
        if (p.repeat) {
            set(CX, a, count);
            if (((op & 0xfe) == 0xa6 || (op & 0xfe) == 0xae) && bool(flags & ZF) != (p.repeat == 0xf3))
                return;
        }
    }
    if (count)
        ip = startIp;
}

void Machine::step() {
    startIp = ip;
    Prefix p;
    bool wide = seg[CS].big();
    p.op32 = wide;
    p.addr32 = wide;
    u8 op;
    for (int bytes = 0;; bytes++) {
        if (bytes >= 15)
            throw Fault{6};
        op = next();
        switch (op) {
            case 0x26:
            case 0x2e:
            case 0x36:
            case 0x3e:
                p.overrideSeg = (op >> 3) & 3;
                continue;
            case 0x64:
            case 0x65:
                p.overrideSeg = FS + (op & 1);
                continue;
            case 0x66:
                p.op32 = !wide;
                continue;
            case 0x67:
                p.addr32 = !wide;
                continue;
            case 0xf0:
                continue;
            case 0xf2:
            case 0xf3:
                p.repeat = op;
                continue;
        }
        break;
    }
    int width = p.op32 ? 4 : 2;
    int n = (op & 1) ? width : 1;
    if (op <= 0x3d && (op & 7) < 6) {
        int fn = op >> 3;
        if (op & 4) {
            u32 imm = fetch(n), v = alu(fn, get(AX, n), imm, n);
            if (fn != 7)
                set(AX, n, v);
        } else {
            u8 m = next();
            int k = (m >> 3) & 7;
            auto o = decode(m, p);
            u32 a = read(o, n), b = get(k, n);
            if (op & 2)
                std::swap(a, b);
            u32 v = alu(fn, a, b, n);
            if (fn != 7) {
                if (op & 2)
                    set(k, n, v);
                else
                    write(o, n, v);
            }
        }
        return;
    }
    int k = op & 7;
    if (op >= 0x40 && op < 0x50) {
        bool c = flags & CF;
        set(k, width, alu(op & 8 ? 5 : 0, get(k, width), 1, width));
        flag(CF, c);
        return;
    }
    if (op >= 0x50 && op < 0x58) {
        push(get(k, width), width);
        return;
    }
    if (op >= 0x58 && op < 0x60) {
        set(k, width, pop(width));
        return;
    }
    if (op >= 0x70 && op < 0x80) {
        i8 disp = i8(next());
        if (test(op))
            jump(ip + disp, wide ? 4 : 2);
        return;
    }
    if (op >= 0x90 && op <= 0x97) {
        u32 v = get(k, width);
        set(k, width, get(AX, width));
        set(AX, width, v);
        return;
    }
    if (op >= 0xb0 && op <= 0xbf) {
        int size = (op & 8) ? width : 1;
        set(k, size, fetch(size));
        return;
    }
    switch (op) {
        case 0x06:
        case 0x0e:
        case 0x16:
        case 0x1e:
            push(seg[op >> 3].selector, width);
            break;
        case 0x07:
        case 0x17:
        case 0x1f:
            loadSeg(op >> 3, u16(pop(width)));
            if (op == 0x17)
                inhibit = 1;
            break;
        case 0x0f:
            extended(p);
            break;
        case 0x27:
        case 0x2f: {
            u32 v = get(AX, 1);
            bool low = (v & 15) > 9 || (flags & AF), high = v > 0x99 || (flags & CF);
            int factor = op == 0x27 ? 1 : -1;
            if (low)
                v += 6 * factor;
            if (high)
                v += 0x60 * factor;
            flag(CF, high);
            flag(AF, low);
            szp(v, 1);
            set(AX, 1, v);
            break;
        }
        case 0x37:
        case 0x3f: {
            bool adjust = (r[AX] & 15) > 9 || (flags & AF);
            if (adjust)
                set(AX, 2, r[AX] + (op == 0x37 ? 0x106 : -0x106));
            flag(CF | AF, adjust);
            r[AX] &= ~0xf0u;
            break;
        }
        case 0x60: {
            u32 oldSp = get(SP, width);
            for (int i = 0; i < 8; i++)
                push(i == SP ? oldSp : get(i, width), width);
            break;
        }
        case 0x61:
            for (int i = 7; i >= 0; i--) {
                u32 v = pop(width);
                if (i != SP)
                    set(i, width, v);
            }
            break;
        case 0x62: {
            u8 m = next();
            auto o = decode(m, p);
            if (o.reg >= 0)
                throw Fault{6};
            i32 v = signedValue(get((m >> 3) & 7, width), width);
            if (v < signedValue(read(o, width), width) ||
                v > signedValue(data(o.seg, o.offset + width, width), width))
                throw Fault{5};
            break;
        }
        case 0x63: {
            u8 m = next();
            auto o = decode(m, p);
            u32 v = read(o, 2), a = r[(m >> 3) & 7] & 3;
            flag(ZF, (v & 3) < a);
            if (flags & ZF)
                write(o, 2, (v & ~3u) | a);
            break;
        }
        case 0x68:
            push(fetch(width), width);
            break;
        case 0x6a:
            push(u32(i8(next())), width);
            break;
        case 0x69:
        case 0x6b: {
            u8 m = next();
            auto o = decode(m, p);
            u32 num = (op == 0x6b) ? u32(i8(next())) : fetch(width);
            set((m >> 3) & 7, width, imul(read(o, width), num, width));
            break;
        }
        case 0x6c:
        case 0x6d:
        case 0x6e:
        case 0x6f:
        case 0xa4:
        case 0xa5:
        case 0xa6:
        case 0xa7:
        case 0xaa:
        case 0xab:
        case 0xac:
        case 0xad:
        case 0xae:
        case 0xaf:
            strings(op, p);
            break;
        case 0x80:
        case 0x81:
        case 0x82:
        case 0x83: {
            u8 m = next();
            int f = (m >> 3) & 7;
            auto o = decode(m, p);
            u32 imm = (op == 0x83) ? u32(i8(next())) : fetch(n);
            u32 v = alu(f, read(o, n), imm, n);
            if (f != 7)
                write(o, n, v);
            break;
        }
        case 0x84:
        case 0x85:
        case 0x86:
        case 0x87:
        case 0x88:
        case 0x89:
        case 0x8a:
        case 0x8b: {
            u8 m = next();
            int i = (m >> 3) & 7;
            auto o = decode(m, p);
            if (op < 0x86)
                alu(4, read(o, n), get(i, n), n);
            else if (op < 0x88) {
                u32 v = read(o, n);
                write(o, n, get(i, n));
                set(i, n, v);
            } else if (op & 2)
                set(i, n, read(o, n));
            else
                write(o, n, get(i, n));
            break;
        }
        case 0x8c:
        case 0x8e: {
            u8 m = next();
            auto o = decode(m, p);
            int s = (m >> 3) & 7;
            if (s > GS || ((op == 0x8e) && s == CS))
                throw Fault{6};
            if (op == 0x8c)
                write(o, o.reg >= 0 ? width : 2, seg[s].selector);
            else {
                loadSeg(s, u16(read(o, 2)));
                if (s == SS)
                    inhibit = 1;
            }
            break;
        }
        case 0x8d: {
            u8 m = next();
            auto o = decode(m, p);
            if (o.reg >= 0)
                throw Fault{6};
            set((m >> 3) & 7, width, o.offset);
            break;
        }
        case 0x8f: {
            u8 m = next();
            u32 val = pop(width);
            write(decode(m, p), width, val);
            break;
        }
        case 0x98:
            set(AX, width, u32(signedValue(r[AX], width / 2)));
            break;
        case 0x99:
            set(DX, width, (r[AX] & sign(width)) ? mask(width) : 0);
            break;
        case 0x9a:
        case 0xea: {
            u32 dest = fetch(width);
            u16 sel = fetch(2);
            branchFar(sel, dest, width, op == 0x9a);
            break;
        }
        case 0x9b:
            break;
        case 0x9c:
            push(flags & ~(VM | RF), width);
            break;
        case 0x9d:
            setFlags(pop(width), width, cpl());
            break;
        case 0x9e:
            flags = (flags & ~0xd5u) | (get(4, 1) & 0xd5);
            break;
        case 0x9f:
            set(4, 1, flags);
            break;
        case 0xa0:
        case 0xa1:
        case 0xa2:
        case 0xa3: {
            u32 off = fetch(p.addr32 ? 4 : 2);
            int s = p.overrideSeg < 0 ? DS : p.overrideSeg;
            if (op & 2)
                put(s, off, n, get(AX, n));
            else
                set(AX, n, data(s, off, n));
            break;
        }
        case 0xa8:
        case 0xa9:
            alu(4, get(AX, n), fetch(n), n);
            break;
        case 0xc0:
        case 0xc1:
        case 0xd0:
        case 0xd1:
        case 0xd2:
        case 0xd3: {
            u8 m = next();
            auto o = decode(m, p);
            int count = op < 0xd0 ? next() : (op & 2) ? get(CX, 1) : 1;
            if (count & 31)
                write(o, n, shift((m >> 3) & 7, read(o, n), count, n));
            break;
        }
        case 0xc2:
        case 0xc3: {
            u32 extra = op == 0xc2 ? fetch(2) : 0;
            ip = pop(width);
            incStack(extra);
            break;
        }
        case 0xc4:
        case 0xc5: {
            u8 m = next();
            auto o = decode(m, p);
            if (o.reg >= 0)
                throw Fault{6};
            u32 v = read(o, width);
            loadSeg(op == 0xc4 ? ES : DS, u16(data(o.seg, o.offset + width, 2)));
            set((m >> 3) & 7, width, v);
            break;
        }
        case 0xc6:
        case 0xc7: {
            u8 m = next();
            auto o = decode(m, p);
            write(o, n, fetch(n));
            break;
        }
        case 0xc8: {
            u16 bytes = fetch(2);
            int nest = next() & 31;
            push(get(BP, width), width);
            u32 base = get(SP, width);
            for (int i = 1; i < nest; i++) {
                set(BP, width, r[BP] - width);
                push(data(SS, get(BP, width), width), width);
            }
            if (nest)
                push(base, width);
            set(BP, width, base);
            incStack(-bytes);
            break;
        }
        case 0xc9:
            set(SP, stack32() ? 4 : 2, r[BP]);
            set(BP, width, pop(width));
            break;
        case 0xca:
        case 0xcb:
            retFar(width, false, op == 0xca ? fetch(2) : 0);
            break;
        case 0xcc:
            interrupt(3, -1, true);
            break;
        case 0xcd: {
            u8 v = next();
            interrupt(v, -1, true);
            break;
        }
        case 0xce:
            if (flags & OF)
                interrupt(4, -1, true);
            break;
        case 0xcf:
            retFar(width, true, 0);
            break;
        case 0xd4: {
            int b = next();
            if (!b)
                throw Fault{0};
            u32 a = get(AX, 1);
            set(AX, 2, (a / b) * 256 + a % b);
            szp(r[AX], 1);
            break;
        }
        case 0xd5: {
            int b = next();
            set(AX, 2, (get(AX, 1) + get(4, 1) * b) & 255);
            szp(r[AX], 1);
            break;
        }
        case 0xd6:
            set(AX, 1, flags & CF ? 255 : 0);
            break;
        case 0xd7:
            set(AX, 1,
                data(p.overrideSeg < 0 ? DS : p.overrideSeg,
                     (r[BX] + get(AX, 1)) & mask(p.addr32 ? 4 : 2), 1));
            break;
        case 0xd8:
        case 0xd9:
        case 0xda:
        case 0xdb:
        case 0xdc:
        case 0xdd:
        case 0xde:
        case 0xdf:
            floating(op, p);
            break;
        case 0xe0:
        case 0xe1:
        case 0xe2:
        case 0xe3: {
            i8 disp = i8(next());
            int size = p.addr32 ? 4 : 2;
            if (op != 0xe3)
                set(CX, size, r[CX] - 1);
            bool take = op == 0xe3 ? !get(CX, size)
                                   : get(CX, size) && (op == 0xe2 || bool(op & 1) == bool(flags & ZF));
            if (take)
                jump(ip + disp, wide ? 4 : 2);
            break;
        }
        case 0xe4:
        case 0xe5:
        case 0xec:
        case 0xed:
            set(AX, n, input((op & 8) ? u16(r[DX]) : next(), n));
            break;
        case 0xe6:
        case 0xe7:
        case 0xee:
        case 0xef:
            output((op & 8) ? u16(r[DX]) : next(), get(AX, n), n);
            break;
        case 0xe8:
        case 0xe9:
        case 0xeb: {
            u32 disp = op == 0xeb ? u32(i8(next())) : fetch(width);
            if (op == 0xe8)
                push(ip, width);
            jump(ip + disp, op == 0xeb ? (wide ? 4 : 2) : width);
            break;
        }
        case 0xf1: {
            if (protectedMode() || seg[CS].selector != 0xf000 || startIp < 0x100 || startIp >= 0x500)
                throw Fault{1};
            u8 vector = next();
            if (startIp != 0x100u + u32(vector) * 4)
                throw Fault{1};
            bios(vector);
            break;
        }
        case 0xf4:
            halted = true;
            break;
        case 0xf5:
            flags ^= CF;
            break;
        case 0xf6:
        case 0xf7: {
            u8 m = next();
            auto o = decode(m, p);
            u32 v = read(o, n);
            switch ((m >> 3) & 7) {
                case 0:
                case 1:
                    alu(4, v, fetch(n), n);
                    break;
                case 2:
                    write(o, n, ~v);
                    break;
                case 3:
                    write(o, n, alu(5, 0, v, n));
                    break;
                case 4:
                case 5:
                    multiply(v, n, m & 8);
                    break;
                case 6:
                case 7:
                    divide(v, n, m & 8);
                    break;
            }
            break;
        }
        case 0xf8:
            flags &= ~CF;
            break;
        case 0xf9:
            flags |= CF;
            break;
        case 0xfa:
            flags &= ~IF;
            break;
        case 0xfb:
            flags |= IF;
            inhibit = 1;
            break;
        case 0xfc:
            flags &= ~DF;
            break;
        case 0xfd:
            flags |= DF;
            break;
        case 0xfe:
        case 0xff: {
            u8 m = next();
            auto o = decode(m, p);
            u32 v = read(o, n);
            int f = (m >> 3) & 7;
            if (f < 2) {
                bool c = flags & CF;
                write(o, n, alu(f ? 5 : 0, v, 1, n));
                flag(CF, c);
            } else if (n == 1)
                throw Fault{6};
            else if (f == 2 || f == 4) {
                if (f == 2)
                    push(ip, n);
                ip = v;
            } else if (f == 3 || f == 5) {
                if (o.reg >= 0)
                    throw Fault{6};
                u16 sel = data(o.seg, o.offset + n, 2);
                branchFar(sel, v, n, f == 3);
            } else if (f == 6)
                push(v, n);
            else
                throw Fault{6};
            break;
        }
        default:
            throw Fault{6};
    }
}

void Machine::run(unsigned budget) {
    if (arm) {
        arm->debug(debug);
        arm->run(budget);
        return;
    }
    if (cluster) {
        cluster->run(budget);
        return;
    }
    if (longCpu) {
        longCpu->run(budget);
        return;
    }
    for (unsigned i = 0; i < budget && !stopped && !waiting; i++) {
        const u32 savedFlags = flags;
        const u32 savedSp = r[SP];
        startIp = ip;
        try {
            if ((steps & 63) == 0 || halted)
                clocks();
            if (inhibit)
                --inhibit;
            else if ((flags & IF) && (master.pending || slave.pending))
                serviceIRQ();
            if (halted) {
                if ((flags & IF) && !(master.mask & 1) && idleJump())
                    continue;
                if (!cooperative || idleTicks < idleQuantum)
                    ticks += 1024;
                return;
            }
            if (debug)
                std::fprintf(stderr, "%llu %s\n", (unsigned long long)steps, status().c_str());
            ++steps;
            ++ticks;
            step();
            irqFaults = 0;
        } catch (Fault f) {
            ++irqFaults;
            if (irqFaults > 8) {
                error = "连续异常 " + std::to_string(f.number);
                stopped = true;
                break;
            }
            ip = startIp;
            flags = savedFlags;
            r[SP] = savedSp;
#ifndef __ANDROID__
            if (debug || f.number == 6)
                std::fprintf(stderr, "trap %d [%d] %s\n", f.number, f.code, status().c_str());
#endif
            try {
                interrupt(f.number, f.code);
            } catch (...) {
                error = "无法处理异常 " + std::to_string(f.number);
                stopped = true;
            }
        } catch (const Error& e) {
            error = e.what();
            ip = startIp;
            stopped = true;
        }
    }
}
} // namespace layer

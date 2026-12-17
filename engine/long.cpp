#include "vm.h"
#include <iomanip>
#include <sstream>

namespace layer {
LongCpu::LongCpu(Machine& b, u64 entry, u64 params, u32 mask)
    : bus(b), userTickMask(mask), tickMask(mask == liveTickMask ? mask : 0) {
    ip = entry;
    q[SI] = params;
    q[SP] = 0x8fff0;
    gdtr = 0x500;
    storePhysical(0x510, 8, 0x00af9b000000ffffULL);
    // Identity map each populated GiB with 2 MiB leaves until the kernel
    // takes over. Each page directory has its own entry in the PDPT.
    storePhysical(0x1000, 8, 0x2003);
    const unsigned count = unsigned((bus.ram.size() + 0x3fffffffULL) >> 30);
    for (unsigned i = 0; i < count; ++i) {
        u32 dir = 0x3000 + i * 0x1000;
        storePhysical(0x2000 + 8 * i, 8, dir | 3);
        for (u32 j = 0; j < 512; ++j)
            storePhysical(dir + 8 * j, 8, (u64(i) << 30) + u64(j) * 0x200000 + 0x83);
    }
}

void LongCpu::invalidateFast(){
    stamp+=2;
    if(stamp>=4096){fast.fill({});stamp=2;}
}

void LongCpu::reset() {
    LAYER_SCOPE(meter,Flush);
    LAYER_COUNT(meter,flushes++);
    codeTag = ~0ULL;
    if(blocks && blocks->turns)blocks->turns->unlink();
    entering=true;
    invalidateFast();
    // A CR3 write can happen on every syscall. Invalidate in O(1), including
    // entries for huge pages, and clear the table once per generation wrap.
    if (!++epoch) {
        for (auto& t : tlb)
            t.epoch = 0;
        for (auto& t : execTlb)
            t.epoch = 0;
        epoch = 1;
    }
}

u64 LongCpu::loadPhysical(u32 addr, int n) {
    if (addr>bus.ram.size()-n) serialize();
    if (group && (addr & ~4095u) == LocalApic::base && n == 4)
        return group->local[core].read(core,addr & 4095,clock());
    if (addr > bus.ram.size() - n) {
        LAYER_SCOPE(meter,Io);
        LAYER_COUNT(meter,io++);
        return bus.ioRead(addr, n) & mask(n);
    }
    const auto* p = bus.ram.data() + addr;
    if (gate) return sharedRead(p,n);
    switch (n) {
        case 1:
            return *p;
        case 2:
            return le16(p);
        case 4:
            return le32(p);
        case 8:
            return le64(p);
        default:
            throw Fault{6};
    }
}

void LongCpu::storePhysical(u32 addr, int n, u64 value) {
    if (addr>bus.ram.size()-n) serialize();
    if (group && (addr & ~4095u) == LocalApic::base && n == 4) {
        unsigned offset = addr & 4095;
        group->local[core].write(offset,u32(value),clock());
        if(offset==0x320 || offset==0x380 || offset==0x3e0)group->reschedule();
        if (offset==0x300 && group->local[core].enabled)
            group->send(core,u32(value));
        return;
    }
    if (addr > bus.ram.size() - n) {
        LAYER_SCOPE(meter,Io);
        LAYER_COUNT(meter,io++);
        bus.ioWrite(addr, n, value);
        return;
    }
    auto* p = bus.ram.data() + addr;
    beforeWrite(addr);
    if((addr&4095)+unsigned(n)>4096)beforeWrite(addr+n-1);
    if (gate) return sharedWrite(p,n,value);
    switch (n) {
        case 1:
            *p = u8(value);
            break;
        case 2:
            put16(p, u16(value));
            break;
        case 4:
            put32(p, u32(value));
            break;
        case 8:
            put64(p, value);
            break;
        default:
            throw Fault{6};
    }
}

u32 LongCpu::walk(u64 addr, bool write, bool user, bool exec) {
    LAYER_SCOPE(meter,Walk);
    LAYER_COUNT(meter,walks++);
    if ((i64(addr) >> 47) != 0 && (i64(addr) >> 47) != -1)
        throw Fault{13, 0};
    auto fault = [&](int reason) {
        cr2 = addr;
#ifdef LAYER_CPU_PROFILE
        if(meter)meter->pageFault();
#endif
        throw Fault{14, reason | (write ? 2 : 0) | (user ? 4 : 0) | ((exec && (efer & 0x800)) ? 16 : 0)};
    };
    u64 page = cr3 & 0x000ffffffffff000ULL;
    bool writable = true, usr = true, noexec = false;
    for (int shift = 39; shift >= 12; shift -= 9) {
        u64 loc = page + ((addr >> shift) & 511) * 8;
        if (loc > bus.ram.size() - 8)
            fault(0);
        u64 v = gate ? sharedRead(bus.ram.data()+loc,8) : le64(bus.ram.data()+loc);
        if (!(v & 1))
            fault(0);
        writable = writable && bool(v & 2);
        usr = usr && bool(v & 4);
        noexec = noexec || ((v >> 63) && (efer & 0x800));
        bool leaf = shift == 12 || (shift < 39 && (v & 128));
        if (leaf &&
            ((user && !usr) || (exec && noexec) || (write && !writable && (user || (cr0 & 0x10000)))))
            fault(1);
        u64 touched = v | 32 | (write && leaf ? 64 : 0);
        if (v != touched) {
            if (gate) {
                beforeWrite(u32(loc));
                auto* entry = reinterpret_cast<u64*>(bus.ram.data()+loc);
                u64 prior = v;
                if (!__atomic_compare_exchange_n(entry, &prior, touched, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    // A concurrent page-table edit must never be overwritten.
                    serialize();
                    return walk(addr,write,user,exec);
                }
            } else storePhysical(u32(loc),8,touched);
        }
        page = v & 0x000ffffffffff000ULL;
        if (leaf) {
            const u64 offset = (1ULL << shift) - 1;
            const u64 phys = (page & ~offset) | (addr & offset);
            return phys > UINT32_MAX ? 0xfffff000 | (addr & 4095) : u32(phys);
        }
    }
    throw Fault{13, 0};
}

u32 LongCpu::translate(u64 addr, bool write, bool sys, bool exec) {
    if (!(cr0 & 0x80000000))
        return u32(addr);
    bool user = !sys && bool(cs & 3);
    u64 tag = ((addr >> 12) << 3) | (user ? 4 : 0) | (write ? 2 : 0) | (exec ? 1 : 0);
    auto& t = exec ? execSlot(tag) : pageSlot(tag);
    if (t.tag != tag || t.epoch != epoch) {
        u32 phys = walk(addr, write, user, exec);
        if(exec && bus.turnCacheActive && t.epoch==epoch && (t.tag&1)){
            // Eviction of an execute translation also ends any proof that
            // used it. Dedicated execTlb ensures data misses never evict code.
            codeTag=~0ULL;
            if(blocks && blocks->turns)blocks->turns->unlink();
        }
        t = {tag, phys & ~4095u, epoch};
    }
    return t.base | (addr & 4095);
}

u64 LongCpu::fetchSlow(int n, u64 tag) {
    if ((ip & 4095) + n <= 4096) {
        const u32 page = translate(ip, false, false, true) & ~4095u;
        if (page <= bus.ram.size() - 4096) {
            codeTag = tag;
            code = bus.ram.data() + page;
            return fetch(n);
        }
    }
    const u64 result = mem(ip, n, false, true);
    ip += n;
    return result;
}

// Only write misses and physical writers need this check. A thread that
// parks in reserve() has already left accelerate(), including all links.
// A second writer can invalidate the same page while this one waits.
void LongCpu::beforeWrite(u32 physical){
    if(!group)return;
    auto& generation=group->codePages[physical>>12];
    if(generation&1){
        serialize();
        if(bus.turnCacheActive)++bus.codeWindow;
        generation+=generation&1;
    }
}

// Fast data entries never cover MMIO, page boundaries or instruction fetches.
// The full walk remains authoritative for access, dirty and user/supervisor bits.
u8* LongCpu::ramPage(u64 addr,bool writing){
    auto& slot=fast[((addr>>12)&(fastPages-1))+(writing?fastPages:0)];
    const u64 tag=(addr&~4095ULL)|stamp|unsigned(bool(cs&3));
    if(slot.match!=tag) [[unlikely]] {
        u32 pa=translate(addr,writing)&~4095u;
        if(pa>bus.ram.size()-4096)return nullptr;
        if(writing)beforeWrite(pa);
        slot={tag,bus.ram.data()+pa};
    }
    return slot.host+(addr&4095);
}

u64 LongCpu::mem(u64 addr, int n, bool sys, bool exec) {
    if(!sys && !exec && (cr0&0x80000000) && (addr&4095)+n<=4096){
        if(auto* p=ramPage(addr,false))
            return gate?sharedRead(p,n):n==8?le64(p):n==4?le32(p):n==2?le16(p):*p;
    }
    if ((addr & 4095) + n <= 4096)
        return loadPhysical(translate(addr, false, sys, exec), n);
    u64 v = 0;
    for (int i = 0; i < n; i++)
        v |= loadPhysical(translate(addr + i, false, sys, exec), 1) << (8 * i);
    return v;
}

void LongCpu::store(u64 addr, int n, u64 v, bool sys) {
    if(!sys && (cr0&0x80000000) && (addr&4095)+n<=4096){
        if(auto* p=ramPage(addr,true)){
            if(gate)return sharedWrite(p,n,v);
            if(n==8)put64(p,v);else if(n==4)put32(p,u32(v));else if(n==2)put16(p,u16(v));else *p=u8(v);
            return;
        }
    }
    if ((addr & 4095) + n <= 4096) {
        storePhysical(translate(addr, true, sys), n, v);
        return;
    }
    (void)translate(addr + n - 1, true, sys);
    for (int i = 0; i < n; i++)
        storePhysical(translate(addr + i, true, sys), 1, v >> (8 * i));
}

LongCpu::Arg LongCpu::decode(u8 m, const Pref& p, int extra, bool lea) {
    int mod = m >> 6, k = m & 7;
    if (mod == 3)
        return {k | p.B(), 0};
    u64 addr = 0;
    if (k == 4) {
        u8 sib = byte();
        int x = ((sib >> 3) & 7) | p.X();
        if (x != 4)
            addr = q[x] << (sib >> 6);
        k = sib & 7;
        if (mod == 0 && k == 5)
            addr += i32(fetch(4));
        else
            addr += q[k | p.B()];
    } else if (mod == 0 && k == 5) {
        i32 disp = i32(fetch(4));
        addr = (compat32 ? 0 : ip + extra) + disp;
    } else
        addr = q[k | p.B()];
    if (mod == 1)
        addr += i8(byte());
    if (mod == 2)
        addr += i32(fetch(4));
    if (p.addr)
        addr = u32(addr);
    return {-1, linear(addr + (lea ? 0 : base(p)))};
}

void LongCpu::szp(u64 v, int n) {
    v &= mask(n);
    flags = (flags & ~u64(SF | ZF | PF)) | (v & high(n) ? SF : 0) | (v ? 0 : ZF) |
            ((std::popcount(v & 255) & 1) ? 0 : PF);
}

u64 LongCpu::alu(int op, u64 a, u64 b, int n) {
    const u64 m = mask(n), s = high(n), carry = flags & CF;
    a &= m;
    b &= m;
    u64 v;
    flags &= ~u64(mathFlags);
    switch (op) {
        case 0:
        case 2: {
            u128 wide = u128(a) + b + (op == 2 ? carry : 0);
            v = u64(wide);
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
            u128 rhs = u128(b) + (op == 3 ? carry : 0);
            v = a - u64(rhs);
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

bool LongCpu::test(int cc) const {
    bool value = false, less = bool(flags & SF) != bool(flags & OF);
    switch ((cc & 15) >> 1) {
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
    return value != bool(cc & 1);
}

u64 LongCpu::shift(int op, u64 v, unsigned count, int n) {
    count &= n == 8 ? 63 : 31;
    if (!count)
        return v;
    u64 m = mask(n), s = high(n);
    v &= m;
    if (op < 4) {
        unsigned w = n * 8 + (op >= 2 ? 1 : 0), k = count % w;
        if (!k && op >= 2)
            return v;
        if (op & 1)
            k = w - k;
        u128 src = v | (op >= 2 ? u128(flags & 1) << (w - 1) : 0);
        u128 wide = (src << k) | (src >> (w - k));
        v = u64(wide) & m;
        flag(CF, op >= 2 ? bool((wide >> (w - 1)) & 1) : (op & 1) ? bool(v & s) : bool(v & 1));
        flag(OF, bool(v & s) != ((op & 1) ? bool(v & (s >> 1)) : bool(flags & CF)));
        return v;
    }
    if (op == 4 || op == 6) {
        flag(CF, (v << (count - 1)) & s);
        v = (v << count) & m;
        flag(OF, bool(v & s) != bool(flags & CF));
    } else {
        if (op == 7)
            v = u64(sx(v, n));
        flag(CF, (v >> (count - 1)) & 1);
        flag(OF, op == 5 && bool(v & s));
        v = (op == 7 ? u64(i64(v) >> count) : (v >> count)) & m;
    }
    szp(v, n);
    return v;
}

void LongCpu::product(u64 b, int n, bool sign) {
    u64 a = reg(AX, n);
    u128 wide = sign ? u128(i128(sx(a, n)) * sx(b, n)) : u128(a) * b;
    flag(CF | OF, sign ? i128(wide) != sx(u64(wide), n) : wide > mask(n));
    if (n == 1)
        putreg(AX, 2, u64(wide));
    else {
        putreg(AX, n, u64(wide));
        putreg(DX, n, u64(wide >> (8 * n)));
    }
}

u64 LongCpu::imul(u64 a, u64 b, int n) {
    i128 v = i128(sx(a, n)) * sx(b, n);
    flag(CF | OF, v != sx(u64(v), n));
    return u64(v) & mask(n);
}

void LongCpu::divide(u64 b, int n, bool sign) {
    if (!b)
        throw Fault{0};
    u128 a = n == 1 ? reg(AX, 2) : ((u128(reg(DX, n)) << (8 * n)) | reg(AX, n));
    u64 quotient, rem;
    if (n==4 && sign) {
        const i64 num=i64(u64(a)),den=i32(b);
        if(num==INT64_MIN && den==-1)throw Fault{0};
        const i64 v=num/den;
        if(v<INT32_MIN || v>INT32_MAX)throw Fault{0};
        quotient=u64(v);rem=u64(num%den);
    } else if(n==4){
        const u64 v=u64(a)/b;
        if(v>UINT32_MAX)throw Fault{0};
        quotient=v;rem=u64(a)%b;
    } else if (sign) {
        i128 num = n == 8 ? i128(a) : sx(u64(a), n * 2);
        i128 den = sx(b, n);
        if (a == (u128(1) << 127) && den == -1)
            throw Fault{0};
        i128 v = num / den;
        if (v != sx(u64(v), n))
            throw Fault{0};
        quotient = u64(v);
        rem = u64(num % den);
    } else {
        if (a / b > mask(n))
            throw Fault{0};
        quotient = u64(a / b);
        rem = u64(a % b);
    }
    if (n == 1)
        putreg(AX, 2, (rem << 8) | (quotient & 255));
    else {
        putreg(AX, n, quotient);
        putreg(DX, n, rem);
    }
}

void LongCpu::strings(u8 op, const Pref& p) {
    int n = op & 1 ? p.size() : 1, a = p.addr ? 4 : 8;
    if (op < 0x70)
        n = std::min(4, n);
    u64 count = p.rep ? reg(CX, a) : 1;
    const u64 delta = (flags & DF) ? u64(-n) : u64(n);
    int quota = 256;
    if (op < 0x70) serialize();
    // Copy or fill only a whole, forward, page-local chunk. The scalar path
    // retains the exact fault boundary for split pages, forward overlap
    // (which replicates earlier bytes), segment overrides and device memory.
    const bool move = (op & 0xfe) == 0xa4;
    if (count >= 8 && !(flags & DF) && !p.segment && (move || (op & 0xfe) == 0xaa)) {
        const unsigned elements = unsigned(std::min<u64>(count, quota));
        const unsigned bytes = elements * n;
        const u64 i = reg(SI, a), j = reg(DI, a);
        if ((j & 4095) + bytes <= 4096 && (!move || (i & 4095) + bytes <= 4096)) {
            const u32 src = move ? translate(i, false) : 0;
            if (src <= bus.ram.size() - bytes) {
                const u32 dst = translate(j, true);
                if (dst <= bus.ram.size() - bytes &&
                    (!move || src + bytes <= dst || dst + bytes <= src)) {
                    auto* out = bus.ram.data() + dst;
                    beforeWrite(dst);
                    if (gate) {
                        // Copy in atomic bus words, with a final partial word.
                        u64 pat = reg(AX,n);
                        for (int lane=n;lane<8;lane*=2) pat |= pat<<(8*lane);
                        for(unsigned pos=0;pos<bytes;) {
                            int k=bytes-pos>=8?8:n;
                            sharedWrite(out+pos,k,move?sharedRead(bus.ram.data()+src+pos,k):pat);
                            pos+=k;
                        }
                        if(move)putreg(SI,a,i+bytes);
                    } else if (move) {
                        std::memcpy(out, bus.ram.data() + src, bytes);
                        putreg(SI, a, i + bytes);
                    } else if (n == 1 || !reg(AX, n)) {
                        std::memset(out, u8(q[AX]), bytes);
                    } else {
                        storePhysical(dst, n, reg(AX, n));
                        for (unsigned used = n; used < bytes; used *= 2)
                            std::memcpy(out + used, out, std::min(used, bytes - used));
                    }
                    putreg(DI, a, j + bytes);
                    putreg(CX, a, count - elements);
                    if (count > elements)
                        ip = start;
                    return;
                }
            }
        }
    }
    while (count && quota--) {
        u64 i = reg(SI, a), j = reg(DI, a), src = linear(i + base(p));
        switch (op & 0xfe) {
            case 0x6c: {
                LAYER_SCOPE(meter,Io);
                LAYER_COUNT(meter,io++);
                store(j, n, bus.input(q[DX], n));
                putreg(DI, a, j + delta);
                break;
            }
            case 0x6e: {
                LAYER_SCOPE(meter,Io);
                LAYER_COUNT(meter,io++);
                bus.output(q[DX], mem(src, n), n);
                putreg(SI, a, i + delta);
                break;
            }
            case 0xa4:
                store(j, n, mem(src, n));
                putreg(SI, a, i + delta);
                putreg(DI, a, j + delta);
                break;
            case 0xa6:
                alu(7, mem(src, n), mem(j, n), n);
                putreg(SI, a, i + delta);
                putreg(DI, a, j + delta);
                break;
            case 0xaa:
                store(j, n, reg(AX, n));
                putreg(DI, a, j + delta);
                break;
            case 0xac:
                putreg(AX, n, mem(src, n));
                putreg(SI, a, i + delta);
                break;
            case 0xae:
                alu(7, reg(AX, n), mem(j, n), n);
                putreg(DI, a, j + delta);
                break;
        }
        --count;
        if (p.rep) {
            putreg(CX, a, count);
            if (((op & 0xfe) == 0xa6 || (op & 0xfe) == 0xae) && bool(flags & ZF) != (p.rep == 0xf3))
                return;
        }
    }
    if (count)
        ip = start;
}

void LongCpu::farCode(u16 selector) {
    // Some 64-bit bzImages temporarily use a flat 32-bit code segment while
    // rebuilding the page tables. Select operand defaults from the actual GDT.
    u64 desc = mem(((selector & 4) ? ldt : gdtr) + (selector & 0xfff8), 8, true);
    if (!(desc & (1ULL << 47)) || !(desc & (1ULL << 43)))
        throw Fault{13, selector & ~3};
    bool wide = desc & (1ULL << 53);
    if (!wide && (!(desc & (1ULL << 54)) || segmentBase(selector, false) != 0))
        throw Error("暂不支持此 64 位兼容代码段");
    compat32 = !wide;
    cs = selector;
}

bool LongCpu::cached() {
    LAYER_SCOPE(meter,Cached);
    const unsigned offset = ip & 4095;
    if (offset > 4096 - 15)return false;
    const u64 tag=(ip & ~4095ULL) | (cs & 3);
    if(codeTag!=tag){
        if(!bus.turnCacheActive || gate || !(cr0&0x80000000))return false;
        // We are inside the precise instruction fault boundary. Fetch only
        // its first page, with execute permissions, never a speculative IP.
        const u32 pa=translate(ip,false,false,true)&~4095u;
        if(pa>bus.ram.size()-4096)return false;
        codeTag=tag;code=bus.ram.data()+pa;
    }
    const u8* p = code + offset;
    const u64 raw = gate ? sharedRead(p,8) : le64(p);
    auto& t = cache[(ip ^ (ip >> 16) ^ (ip >> 32)) & (slots - 1)];
    if (t.bytes != raw || t.compat != compat32 ||
        (t.length>8 && t.suffix!=(gate?u32(sharedRead(p+8,4)):le32(p+8)))) [[unlikely]] {
        LAYER_COUNT(meter,cacheDecode++);
        if (gate) {
            u8 snapshot[16]{};
            put64(snapshot,raw);
            if (offset<=4096-16) put64(snapshot+8,sharedRead(p+8,8));
            else for (int i=8;i<15;++i)snapshot[i]=u8(sharedRead(p+i,1));
            t.parse(snapshot,raw,compat32);
        } else t.parse(p, raw, compat32);
    }
    entering=t.kind==Cached::Slow || (t.kind>=Cached::Cond && t.kind<=Cached::Return) || t.kind==Cached::Indirect;
    if (t.kind == Cached::Slow)
        return false;
    rex = t.prefix;
    ip += t.length;
    // Sample long straight-line runs independently of the heat of their
    // first block. This also re-enters the translator after an early exit.
    if((ip&31)<t.length)entering=true;
    const unsigned a = t.a, b = t.b, n = t.width;
    int stack = compat32 ? 4 : 8;
    if (t.vectorOp() && (cr0 & 8))
        throw Fault{7};
    auto addr = [&] {
        u64 address = t.disp;
        if (b < 16)
            address += q[b];
        if (b == 17)
            address += ip;
        if (t.index != 16)
            address += q[t.index] << t.scale;
        if(t.segment && t.kind!=Cached::Lea)
            address+=t.segment==0x64?fs:gs;
        return linear(address);
    };
    switch (t.kind) {
        case Cached::Mov:
            putreg(a, n, reg(b, n));
            break;
        case Cached::Store:
            store(addr(), n, reg(a, n));
            break;
        case Cached::Load:
            putreg(a, n, mem(addr(), n));
            break;
        case Cached::Lea:
            putreg(a, n, addr());
            break;
        case Cached::Extend: {
            u64 value = t.fn & 1 ? reg(b, n) : mem(addr(), n);
            putreg(a, t.big, t.fn & 8 ? u64(sx(value, n)) : value);
            break;
        }
        case Cached::IncDec: {
            bool carry = flags & CF;
            putreg(a, n, alu(t.fn, reg(a, n), 1, n));
            flag(CF, carry);
            break;
        }
        case Cached::IncMem: {
            bool carry=flags&CF;
            u64 at=addr();
            auto v=alu(t.fn,mem(at,n),1,n);
            store(at,n,v);
            flag(CF,carry);
            break;
        }
        case Cached::SetIf:
            if(t.big)putreg(a,1,test(t.fn));
            else store(addr(),1,test(t.fn));
            break;
        case Cached::MoveIf: {
            u64 v = t.big ? reg(b, n) : mem(addr(), n);
            // A 32-bit CMOV clears the high half even when not taken.
            putreg(a,n,test(t.fn)?v:reg(a,n));
            break;
        }
        case Cached::TestMem:
            alu(4, mem(addr(), n), reg(a, n), n);
            break;
        case Cached::TestBitsMem:
            alu(4, mem(addr(), n), t.value, n);
            break;
        case Cached::StoreLiteral:
            store(addr(), n, t.value);
            break;
        case Cached::BinaryFromMem: {
            u64 v = alu(t.fn, reg(a, n), mem(addr(), n), n);
            if (t.fn != 7)
                putreg(a, n, v);
            break;
        }
        case Cached::BinaryToMem:
        case Cached::ImmediateMem: {
            u64 at = addr();
            u64 rhs = t.kind == Cached::BinaryToMem ? reg(a, n) : u64(t.value);
            u64 v = alu(t.fn, mem(at, n), rhs, n);
            if (t.fn != 7)
                store(at, n, v);
            break;
        }
        case Cached::Binary:
        case Cached::Immediate: {
            u64 rhs = t.kind == Cached::Binary ? reg(b, n) : u64(t.value);
            u64 v = alu(t.fn, reg(a, n), rhs, n);
            if (t.fn != 7)
                putreg(a, n, v);
            break;
        }
        case Cached::Test:
            alu(4, reg(a, n), reg(b, n), n);
            break;
        case Cached::TestBits:
            alu(4, reg(a, n), t.value, n);
            break;
        case Cached::Shift:
            putreg(a, n, shift(t.fn, reg(a, n), t.value < 0 ? u8(q[CX]) : t.value, n));
            break;
        case Cached::Cond:
            if (test(t.fn))
                ip += t.value;
            break;
        case Cached::Jump:
            ip += t.value;
            break;
        case Cached::Call:
            push(ip, stack);
            ip += t.value;
            break;
        case Cached::Return:
            ip = pop(stack);
            break;
        case Cached::PushReg:
            push(q[a], stack);
            break;
        case Cached::PopReg:
            putreg(a, stack, pop(stack));
            break;
        case Cached::Literal:
            putreg(a, n, t.constant());
            break;
        case Cached::Indirect: {
            const u64 target = t.big ? reg(b, stack) : mem(addr(), stack);
            if (t.fn == 2)
                push(ip, stack);
            ip = target;
            break;
        }
        case Cached::BitScan: {
            const u64 v = t.big ? reg(b, n) : mem(addr(), n);
            flag(ZF, v == 0);
            if (v)
                putreg(a, n, t.fn ? 63 - std::countl_zero(v) : std::countr_zero(v));
            break;
        }
        case Cached::ByteSwap:
            q[a]=n==8?__builtin_bswap64(q[a]):__builtin_bswap32(u32(q[a]));
            break;
        case Cached::Multiply:{
            auto rhs=t.big?reg(b,n):mem(addr(),n);
            putreg(a,n,imul(t.fn?u64(i64(t.value)):reg(a,n),rhs,n));
            break;
        }
        case Cached::Exchange:case Cached::LockedAdd:case Cached::LockedCompare:{
            Arg operand{-1,addr()};
            u64 rhs=reg(a,n);
            if(t.kind==Cached::LockedCompare){
                u64 expected=reg(AX,n);
                auto old=lockedUpdate(operand,n,[&](u64 v){return v==expected?rhs:v;});
                alu(7,expected,old,n);
                if(old!=expected)putreg(AX,n,old);
            }else{
                auto old=lockedUpdate(operand,n,[&](u64 v){
                    return t.kind==Cached::LockedAdd?alu(0,v,rhs,n):rhs;
                });
                putreg(a,n,old);
            }
            break;
        }
        case Cached::Invert:
            putreg(a,n,~reg(a,n));
            break;
        case Cached::Negate:
            putreg(a,n,alu(5,0,reg(a,n),n));
            break;
        case Cached::XmmLoad:
            if (!t.big && t.alignedMove() && (addr() & 15))
                throw Fault{13, 0};
            xmm[a] = t.big ? xmm[b] : vread({-1, addr()});
            break;
        case Cached::XmmStore:
            if (!t.big && t.alignedMove() && (addr() & 15))
                throw Fault{13, 0};
            if (t.big)
                xmm[b] = xmm[a];
            else
                vwrite({-1, addr()}, xmm[a]);
            break;
        case Cached::XmmXor:
            for (int k = 0; k < 16; ++k)
                xmm[a].b[k] ^= xmm[b].b[k];
            break;
        case Cached::XmmEqual:
            for (int k = 0; k < 16; ++k)
                xmm[a].b[k] = xmm[a].b[k] == xmm[b].b[k] ? 255 : 0;
            break;
        case Cached::XmmMin:
            for (int k = 0; k < 16; ++k)
                xmm[a].b[k] = std::min(xmm[a].b[k], xmm[b].b[k]);
            break;
        case Cached::XmmMask: {
            u32 bits = 0;
            for (int k = 0; k < 16; ++k)
                bits |= u32(xmm[b].b[k] >> 7) << k;
            putreg(a, 4, bits);
            break;
        }
        case Cached::SignPair:
            putreg(DX,n,(q[AX]&high(n))?~0ULL:0);
            break;
        case Cached::Divide:
            divide(t.big?reg(b,n):mem(addr(),n),n,t.fn==7);
            entering=true;
            break;
        case Cached::Nop:
            break;
        case Cached::XmmPacked:case Cached::XmmShift:
        case Cached::XmmGprLoad:case Cached::XmmGprStore:
        case Cached::XmmHalf:case Cached::XmmFloat:
        case Cached::XmmLowLoad:case Cached::XmmLowStore:
        case Cached::Slow:
            return false;
    }
    return true;
}

void LongCpu::step() {
    LAYER_SCOPE(meter,Step);
#ifdef LAYER_CPU_PROFILE
    // Record only bytes the guest actually decoded. Never fetch extra
    // bytes on a boundary, or log operands, addresses or immediates.
    struct Operation {
        profile::CpuMeter* m;
        ~Operation(){if(m && m->op<m->count.ops.size())++m->count.ops[m->op];}
    } operation{meter};
    if(meter)meter->op=meter->count.ops.size();
#endif
    start = ip;
    Pref p;
    u8 op;
    p.addr = compat32;
    for (int i = 0;; i++) {
        if (i >= 15)
            throw Fault{6};
        op = byte();
        if (!compat32 && (op & 0xf0) == 0x40) {
            p.rex = op;
            continue;
        }
        switch (op) {
            case 0x26:
            case 0x2e:
            case 0x36:
            case 0x3e:
            case 0x64:
            case 0x65:
                p.segment = op;
                p.rex = 0;
                continue;
            case 0x66:
                p.opsize = true;
                p.rex = 0;
                continue;
            case 0x67:
                if (compat32)
                    throw Fault{6};
                p.addr = true;
                p.rex = 0;
                continue;
            case 0xf0:
                p.locked = true;
                p.rex = 0;
                continue;
            case 0xf2:
            case 0xf3:
                p.rep = op;
                p.rex = 0;
                continue;
        }
        break;
    }
    rex = p.rex != 0;
#ifdef LAYER_CPU_PROFILE
    if(meter)meter->opcode(0,p.pp(),op);
#endif
    if (p.locked && !(op < 0x38 && (op & 7) <= 1) && op != 0x0f && op != 0x80 &&
        op != 0x81 && op != 0x83 && op != 0x86 && op != 0x87 && op != 0xf6 &&
        op != 0xf7 && op != 0xfe && op != 0xff)
        throw Fault{6};
    if (op==0xc4 || op==0xc5) {
        vex(op,p);
        return;
    }
    int w = p.size(), n = op & 1 ? w : 1, stack = p.opsize && !(p.rex & 8) ? 2 : compat32 ? 4 : 8;
    int nearSize = compat32 ? stack : 8;
    int k = (op & 7) | p.B();
    if (op <= 0x3d && (op & 7) < 6) {
        int fn = op >> 3;
        if (op & 4) {
            u64 operand = imm(n), v = alu(fn, reg(AX, n), operand, n);
            if (fn != 7)
                putreg(AX, n, v);
        } else {
            u8 m = byte();
            int j = p.reg(m);
            Arg o = decode(m, p);
            if (p.locked) {
                const u64 rhs = reg(j, n);
                lockedUpdate(o, n, [&](u64 a) { return alu(fn, a, rhs, n); });
                return;
            }
            u64 a = read(o, n), b = reg(j, n);
            if (op & 2)
                std::swap(a, b);
            u64 v = alu(fn, a, b, n);
            if (fn != 7) {
                if (op & 2)
                    putreg(j, n, v);
                else
                    write(o, n, v);
            }
        }
        return;
    }
    if (compat32 && (op & 0xf0) == 0x40) {
        bool carry = flags & CF;
        putreg(k, w, alu((op & 8) ? 5 : 0, reg(k, w), 1, w));
        flag(CF, carry);
        return;
    }
    if (op >= 0x50 && op <= 0x57) {
        push(reg(k, stack), stack);
        return;
    }
    if (op >= 0x58 && op <= 0x5f) {
        putreg(k, stack, pop(stack));
        return;
    }
    if (op >= 0x70 && op <= 0x7f) {
        i8 disp = i8(byte());
        if (test(op))
            ip += disp;
        return;
    }
    if (op >= 0x90 && op <= 0x97) {
        if (!k)
            return;
        u64 v = reg(k, w);
        putreg(k, w, reg(AX, w));
        putreg(AX, w, v);
        return;
    }
    if (op >= 0xb0 && op <= 0xbf) {
        int width = op & 8 ? w : 1;
        putreg(k, width, fetch(width));
        return;
    }
    switch (op) {
        case 0x0f:
            extended(p);
            break;
        case 0x60:
        case 0x61: {
            if (!compat32)
                throw Fault{6};
            if (op == 0x60) {
                u64 original = q[SP];
                for (int i = 0; i < 8; ++i)
                    push(i == SP ? original : q[i], w);
            } else {
                // Complete the stack reads before modifying registers. A page
                // fault must be restartable without a half-restored context.
                u64 values[8]{};
                for (int i = 7; i >= 0; --i)
                    if (i != SP)
                        values[i] = mem(linear(q[SP] + (7 - i) * w), w);
                for (int i = 0; i < 8; ++i)
                    if (i != SP)
                        putreg(i, w, values[i]);
                q[SP] = u32(q[SP] + 8 * w);
            }
            break;
        }
        case 0x63: {
            u8 m = byte();
            auto o = decode(m, p);
            if (compat32) {
                u16 old = read(o, 2), rpl = q[p.reg(m)] & 3;
                if ((old & 3) < rpl)
                    write(o, 2, (old & ~3) | rpl);
                flag(ZF, (old & 3) < rpl);
                break;
            }
            putreg(p.reg(m), w, sx(read(o, w == 2 ? 2 : 4), w == 2 ? 2 : 4));
            break;
        }
        case 0x68:
            push(imm(stack), stack);
            break;
        case 0x6a:
            push(i8(byte()), stack);
            break;
        case 0x69:
        case 0x6b: {
            u8 m = byte();
            auto o = decode(m, p, op == 0x6b ? 1 : std::min(w, 4));
            u64 raw = op == 0x6b ? u64(i8(byte())) : imm(w);
            putreg(p.reg(m), w, imul(read(o, w), raw, w));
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
        case 0x83: {
            u8 m = byte();
            auto o = decode(m, p, op == 0x83 ? 1 : std::min(n, 4));
            int f = (m >> 3) & 7;
            u64 b = op == 0x83 ? u64(i8(byte())) : imm(n);
            if (p.locked) {
                if (f == 7)
                    throw Fault{6};
                lockedUpdate(o, n, [&](u64 a) { return alu(f, a, b, n); });
                break;
            }
            u64 v = alu(f, read(o, n), b, n);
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
            u8 m = byte();
            auto o = decode(m, p);
            int j = p.reg(m);
            if (op < 0x86)
                alu(4, read(o, n), reg(j, n), n);
            else if (op < 0x88) {
                const u64 rhs = reg(j, n);
                u64 v;
                if (o.k < 0 || p.locked)
                    v = lockedUpdate(o, n, [rhs](u64) { return rhs; });
                else {
                    v = read(o, n);
                    write(o, n, rhs);
                }
                putreg(j, n, v);
            } else if (op & 2)
                putreg(j, n, read(o, n));
            else
                write(o, n, reg(j, n));
            break;
        }
        case 0x8c:
        case 0x8e: {
            u8 m = byte();
            auto o = decode(m, p);
            int s = (m >> 3) & 7;
            if (s > 5)
                throw Fault{6};
            if (op == 0x8c)
                write(o, o.k >= 0 ? w : 2, segment(s));
            else {
                setSegment(s, read(o, 2));
                if (s == SS)
                    inhibit = 1;
            }
            break;
        }
        case 0x8d: {
            u8 m = byte();
            auto o = decode(m, p, 0, true);
            if (o.k >= 0)
                throw Fault{6};
            putreg(p.reg(m), w, o.addr);
            break;
        }
        case 0x8f: {
            u8 m = byte();
            auto v = pop(stack);
            write(decode(m, p), stack, v);
            break;
        }
        case 0x98:
            putreg(AX, w, sx(q[AX], w / 2));
            break;
        case 0x99:
            putreg(DX, w, (q[AX] & high(w)) ? ~0ULL : 0);
            break;
        case 0x9b:
            break;
        case 0x9c:
            push(flags & ~u64(RF | VM), stack);
            break;
        case 0x9d: {
            u64 changed = 0x257fd5 & mask(stack);
            if (cs & 3)
                changed &= ~u64(IF | IOPL);
            flags = ((flags & ~changed) | (pop(stack) & changed) | 2);
            break;
        }
        case 0x9e:
            flags = (flags & ~0xd5ULL) | ((q[AX] >> 8) & 0xd5);
            break;
        case 0x9f:
            q[AX] = (q[AX] & ~0xff00ULL) | ((flags & 255) << 8);
            break;
        case 0xa0:
        case 0xa1:
        case 0xa2:
        case 0xa3: {
            u64 addr = linear(base(p) + fetch(p.addr ? 4 : 8));
            if (op & 2)
                store(addr, n, reg(AX, n));
            else
                putreg(AX, n, mem(addr, n));
            break;
        }
        case 0xa8:
        case 0xa9:
            alu(4, reg(AX, n), imm(n), n);
            break;
        case 0xc0:
        case 0xc1:
        case 0xd0:
        case 0xd1:
        case 0xd2:
        case 0xd3: {
            u8 m = byte();
            auto o = decode(m, p, op < 0xd0 ? 1 : 0);
            int count = op < 0xd0 ? byte() : op & 2 ? u8(q[CX]) : 1;
            write(o, n, shift((m >> 3) & 7, read(o, n), count, n));
            break;
        }
        case 0xc2:
        case 0xc3: {
            u64 extra = op == 0xc2 ? fetch(2) : 0;
            ip = pop(nearSize);
            q[SP] += extra;
            break;
        }
        case 0xc6:
        case 0xc7: {
            u8 m = byte();
            auto o = decode(m, p, std::min(n, 4));
            write(o, n, imm(n));
            break;
        }
        case 0xc8: {
            u16 amount = fetch(2);
            int depth = byte() & 31;
            push(q[BP], stack);
            u64 addr = q[SP];
            for (int i = 1; i < depth; i++)
                push(mem(q[BP] - i * stack, stack), stack);
            if (depth)
                push(addr, stack);
            q[BP] = addr;
            q[SP] -= amount;
            break;
        }
        case 0xc9:
            q[SP] = q[BP];
            putreg(BP, stack, pop(stack));
            break;
        case 0xca:
        case 0xcb: {
            u16 extra = op == 0xca ? fetch(2) : 0;
            ip = pop(w);
            farCode(u16(pop(w)));
            q[SP] += extra;
            break;
        }
        case 0xcc:
            interrupt(3, -1, true);
            break;
        case 0xcd: {
            u8 num = byte();
            interrupt(num, -1, true);
            break;
        }
        case 0xcf: {
            u64 target = pop(w);
            u16 newCs = pop(w);
            u64 saved = pop(w), sp = pop(w);
            u16 newSs = pop(w);
            farCode(newCs);
            ss = newSs;
            ip = compat32 ? u32(target) : target;
            flags = (saved & 0x257fd5) | 2;
            q[SP] = compat32 ? u32(sp) : sp;
            break;
        }
        case 0xd7:
            putreg(AX, 1, mem(linear(base(p) + ((q[BX] + (q[AX] & 255)) & mask(p.addr ? 4 : 8))), 1));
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
            i8 disp = i8(byte());
            int a = p.addr ? 4 : 8;
            if (op != 0xe3)
                putreg(CX, a, q[CX] - 1);
            bool take = op == 0xe3 ? !reg(CX, a)
                                   : reg(CX, a) && (op == 0xe2 || bool(op & 1) == bool(flags & ZF));
            if (take)
                ip += disp;
            break;
        }
        case 0xe4:
        case 0xe5:
        case 0xe6:
        case 0xe7:
        case 0xec:
        case 0xed:
        case 0xee:
        case 0xef: {
            u16 port = (op & 8) ? u16(q[DX]) : byte();
            LAYER_SCOPE(meter,Io);
            LAYER_COUNT(meter,io++);
            serialize();
            n = std::min(4, n);
            if (op & 2)
                bus.output(port, u32(reg(AX, n)), n);
            else
                putreg(AX, n, bus.input(port, n));
            break;
        }
        case 0xe8:
        case 0xe9:
        case 0xeb: {
            // The padding prefixes in TLS call sequences must not shrink
            // the return address of a long-mode near call.
            i64 disp = op == 0xeb ? i8(byte()) : i32(fetch(4));
            if (op == 0xe8)
                push(ip, nearSize);
            ip += disp;
            break;
        }
        case 0xea: {
            if (!compat32)
                throw Fault{6};
            u64 target=fetch(w);
            farCode(u16(fetch(2)));
            ip=target;
            break;
        }
        case 0xf4:
            if (group)
                asleep = true;
            else
                bus.halted = true;
            break;
        case 0xf5:
            flags ^= CF;
            break;
        case 0xf6:
        case 0xf7: {
            u8 m = byte();
            int f = (m >> 3) & 7;
            auto o = decode(m, p, f <= 1 ? std::min(n, 4) : 0);
            if (p.locked) {
                if (f != 2 && f != 3)
                    throw Fault{6};
                lockedUpdate(o, n, [&](u64 v) { return f == 2 ? ~v : alu(5, 0, v, n); });
                break;
            }
            u64 v = read(o, n);
            switch (f) {
                case 0:
                case 1:
                    alu(4, v, imm(n), n);
                    break;
                case 2:
                    write(o, n, ~v);
                    break;
                case 3:
                    write(o, n, alu(5, 0, v, n));
                    break;
                case 4:
                case 5:
                    product(v, n, m & 8);
                    break;
                case 6:
                case 7:
                    divide(v, n, m & 8);
                    break;
            }
            break;
        }
        case 0xf8:
            flags &= ~u64(CF);
            break;
        case 0xf9:
            flags |= CF;
            break;
        case 0xfa:
            flags &= ~u64(IF);
            break;
        case 0xfb:
            flags |= IF;
            inhibit = 1;
            break;
        case 0xfc:
            flags &= ~u64(DF);
            break;
        case 0xfd:
            flags |= DF;
            break;
        case 0xfe:
        case 0xff: {
            u8 m = byte();
            int f = (m >> 3) & 7;
            auto o = decode(m, p);
            if (p.locked && f >= 2)
                throw Fault{6};
            if (f < 2) {
                bool c = flags & CF;
                if (p.locked)
                    lockedUpdate(o, n, [&](u64 a) { return alu(f ? 5 : 0, a, 1, n); });
                else
                    write(o, n, alu(f ? 5 : 0, read(o, n), 1, n));
                flag(CF, c);
            } else if (n == 1)
                throw Fault{6};
            else if (f == 2 || f == 4) {
                u64 target = read(o, nearSize);
                if (f == 2)
                    push(ip, nearSize);
                ip = target;
            } else if (f == 5 && compat32 && o.k < 0) {
                auto dest = mem(o.addr,w);
                farCode(u16(mem(o.addr+w,2)));
                ip = dest;
            } else if (f == 6)
                push(read(o, stack), stack);
            else
                throw Fault{6};
            break;
        }
        default:
            throw Fault{6};
    }
}

u64 LongCpu::segmentBase(u16 selector, bool upper) {
    if (!(selector & ~3))
        return 0;
    u64 addr = ((selector & 4) ? ldt : gdtr) + (selector & 0xfff8);
    u64 d = mem(addr, 8, true);
    return ((d >> 16) & 0xffffff) | ((d >> 32) & 0xff000000ULL) |
           (upper ? mem(addr + 8, 4, true) << 32 : 0);
}

void LongCpu::setSegment(int s, u16 v) {
    switch (s) {
        case ES:
            es = v;
            break;
        case DS:
            ds = v;
            break;
        case SS:
            ss = v;
            break;
        case FS:
            fsSel = v;
            fs = segmentBase(v, false);
            break;
        case GS:
            gsSel = v;
            gs = segmentBase(v, false);
            break;
        default:
            throw Fault{6};
    }
}

u16 LongCpu::segment(int s) const {
    const u16 values[] = {es, cs, ss, ds, fsSel, gsSel};
    if (s > 5)
        throw Fault{6};
    return values[s];
}

void LongCpu::interrupt(int number, int code, bool software) {
    LAYER_SCOPE(meter,Interrupt);
    LAYER_COUNT(meter,irq++);
    if ((u32(number) << 4) + 15 > idtrLimit)
        throw Fault{13, 0};
    u64 ptr = idtr + 16 * number, low = mem(ptr, 8, true), highPart = mem(ptr + 8, 4, true);
    int type = (low >> 40) & 15;
    if (!(low & (1ULL << 47)) || (type != 14 && type != 15))
        throw Fault{13, 0};
    unsigned privilege = cs & 3;
    if (software && privilege > ((low >> 45) & 3))
        throw Fault{13, 0};
    u64 target = (highPart << 32) | ((low >> 32) & 0xffff0000) | (low & 65535);
    u16 dest = (low >> 16) & 65535;
    int ist = (low >> 32) & 7;
    u64 oldStack = q[SP], oldFlags = flags;
    u16 oldSs = ss, oldCs = cs;
    if (ist)
        q[SP] = mem(tss + 36 + (ist - 1) * 8, 8, true);
    else if (privilege)
        q[SP] = mem(tss + 4, 8, true);
    if (privilege)
        ss = 0;
    q[SP] &= ~15ULL;
    cs = dest & ~3;
    compat32 = false;
    flags &= ~u64(RF | TF | NT | VM);
    if (type == 14)
        flags &= ~u64(IF);
    if (group)
        asleep = false;
    else
        bus.halted = false;
    push(oldSs);
    push(oldStack);
    push(oldFlags);
    push(oldCs);
    push(ip);
    if (code >= 0)
        push(u32(code));
    ip = target;
}

// This opt-in CPU profile is restricted to the x86_64_virt image. Ordinary
// PC guests keep their previous feature set and saved state format.
bool LongCpu::wideVectors() const {return bus.bundled[0]!=nullptr;}

void LongCpu::cpuid() {
    u32 leaf = q[AX], subleaf = q[CX];
    q[AX] = q[BX] = q[CX] = q[DX] = 0;
    // Offer APIC and the actual CPU topology only for a configured cluster.
    switch (leaf) {
        case 0:
            q[AX] = group || wideVectors() ? 0x15 : 4;
            q[BX] = 0x756e6547;
            q[DX] = 0x49656e69;
            q[CX] = 0x6c65746e;
            break;
        case 1:
            q[AX] = 0x000006f6;
            // Report the 64-byte cache line in EBX together with CLFSH.
            // Some older Ubuntu kernels use this to align boot-time slabs.
            q[BX] = (1 << 16) | (8 << 8);
            q[DX] = 0x0781a97f | (1u << 19);
            if(wideVectors()){
                // The bundled image has unconditional VEX instructions. Its
                // kernel must save the YMM component on context switches.
                // User-mode code generators should target the complete SSE2
                // baseline, not infer a full AVX implementation from that.
                q[CX]=(1u<<26)|((cr4 & (1u<<18)) ? (1u<<27) : 0);
                if(!(cs&3))q[CX]|=1u<<28;
            }
            if (group) {
                q[BX] = (core << 24) | (group->count << 16) | (8 << 8);
                q[DX] |= (1u<<9) | (1u<<28);
            }
            break;
        case 2:
            q[AX] = 1;
            break;
        case 4:
            if (group && !subleaf) {
                q[AX] = 0x123 | ((group->count-1)<<26);
                q[BX] = (7u<<22)|63;
                q[CX] = 511;
            }
            break;
        case 7:
            if (!subleaf) {
                // Advertise IA32_ARCH_CAPABILITIES so Linux knows this
                // software CPU is not vulnerable to Meltdown (disables KPTI).
                q[DX] = 1u << 29;
            }
            break;
        case 0xd:
            if(wideVectors()){
                if (subleaf==0){
                    q[AX]=7;
                    q[BX]=(xcr0&4)?832:576;
                    q[CX]=832;
                } else if(subleaf==2){
                    q[AX]=256;
                    q[BX]=576;
                }
            }
            break;
        case 0x15:
            if (group) {
                // Both TSC and LAPIC count 16 cycles per 16x PIT bus tick.
                q[AX] = q[BX] = 1;
                q[CX] = 1193182u * 16 * 16;
            }
            break;
        case 0x80000000:
            q[AX] = 0x80000008;
            break;
        case 0x80000001:
            q[DX] = (1u << 29) | (1u << 20) | (1u << 11);
            q[CX] = 1;
            break;
        case 0x80000002:
            q[AX] = 0x6579614c;
            q[BX] = 0x38782072;
            q[CX] = 0x34362d36;
            q[DX] = 0x55504320;
            break;
        case 0x80000007:
            q[DX] = 256;
            break;
        case 0x80000008:
            q[AX] = (48 << 8) | 36;
            if (group)
                q[CX] = group->count-1;
            break;
    }
}

void LongCpu::msr(bool write) {
    u64 val = (q[DX] << 32) | u32(q[AX]);
    u64* ptr = nullptr;
    switch (u32(q[CX])) {
        case 0x10:
            if (write)
                tscBias = val - clock() * 16;
            else
                val = clock() * 16 + tscBias;
            break;
        case 0x1b:
            serialize();
            if (!group)
                val=0;
            else if (write)
                group->local[core].enabled=bool(val&0x800);
            else
                val=LocalApic::base|(!core?0x100:0)|(group->local[core].enabled?0x800:0);
            break;
        case 0x10a:
            // RDCL_NO | SKIP_L1DFL_VMENTRY | SSB_NO | MDS_NO | TAA_NO
            if (!write)
                val = 0x139;
            break;
        case 0x174:
            ptr = &sysCS;
            break;
        case 0x175:
            ptr = &sysEsp;
            break;
        case 0x176:
            ptr = &sysEip;
            break;
        case 0x277:
            ptr = &pat;
            break;
        case 0xc0000080:
            if (write && ((efer ^ val) & 0x800))
                reset();
            ptr = &efer;
            break;
        case 0xc0000081:
            ptr = &star;
            break;
        case 0xc0000082:
            ptr = &lstar;
            break;
        case 0xc0000083:
            ptr = &cstar;
            break;
        case 0xc0000084:
            ptr = &sysmask;
            break;
        case 0xc0000100:
            ptr = &fs;
            break;
        case 0xc0000101:
            ptr = &gs;
            break;
        case 0xc0000102:
            ptr = &kgs;
            break;
        case 0xc0000103:
            ptr = &tscAux;
            break;
        default:
            val = 0;
            break;
    }
    if (ptr) {
        if (write)
            *ptr = val;
        else
            val = *ptr;
    }
    if (!write) {
        q[AX] = u32(val);
        q[DX] = u32(val >> 32);
    }
}

std::string LongCpu::status() const {
    std::ostringstream s;
    s << std::hex << "RIP " << cs << ":" << ip << " flags=" << flags << " CR2=" << cr2 << " CR3=" << cr3
      << " CR4=" << cr4 << " GS=" << gs << " FS=" << fs;
    for (int i = 0; i < 16; i++)
        s << " r" << std::dec << i << "=" << std::hex << q[i];
    s << " bytes ";
    for (int i = 0; i < 16; i++)
        try {
            s << std::setfill('0') << std::setw(2) << const_cast<LongCpu*>(this)->mem(ip + i, 1, true)
              << " ";
        } catch (...) {
            break;
        }
    return s.str();
}

void LongCpu::run(unsigned budget) {
    enableTranslation();
    bool fastBlocks=blocks && bus.translateBlocks && !bus.debug;
    for (unsigned i = 0; i < budget && !bus.stopped; i++) {
        u64 savedFlags = flags, savedSp = q[SP];
        start = ip;
        try {
            if ((bus.steps & 63) == 0 || bus.halted || bus.ticks>=bus.nextTick)
                bus.clocks();
            const bool shadow=inhibit!=0;
            if (inhibit)
                --inhibit;
            else if ((flags & IF) && (bus.master.pending || bus.slave.pending)) {
                int irq = bus.master.take(true);
                if (irq == 2) {
                    int sec = bus.slave.take(true);
                    interrupt(bus.slave.base + (sec < 0 ? 7 : sec));
                } else if (irq >= 0)
                    interrupt(bus.master.base + irq);
            }
            if (bus.halted) {
                if ((flags & IF) && !(bus.master.mask & 1) && bus.nextTick > bus.ticks &&
                    bus.nextTick != UINT64_MAX) {
                    if (bus.idleJump())
                        continue;
                    return;
                }
                bus.ticks += 1024;
                return;
            }
            if(fastBlocks && entering && !shadow){
                if(userTickMask && !tickMask && (cs&3)==3)tickMask=userTickMask;
                unsigned left=std::min(budget-i,64u-unsigned(bus.steps&63));
                // During pure RAM execution no new input can be queued.
                // Bound the batch by the next PIT deadline in guest ticks,
                // accounting for the partial tick already in progress.
                if(left<budget-i && bus.nextTick>bus.ticks &&
                    !bus.slave.pending && bus.rawKeys.empty() && bus.comIn.empty() &&
                    !bus.pointer.pending() && !(bus.cmos[11]&64))
                    left=std::min(budget-i,32768u);
                if(bus.nextTick>bus.ticks && bus.nextTick-bus.ticks<=left)
                    left=std::min(left,unsigned((bus.nextTick-bus.ticks)*(tickMask+1)
                                                -(bus.steps&tickMask)));
                unsigned done=accelerate(left);
                if(done){
                    bus.ticks+=((bus.steps&tickMask)+done)/(tickMask+1);
                    bus.steps+=done;i+=done-1;
                    continue;
                }
            }
            savedFlags = flags;
            savedSp = q[SP];
            start = ip;
            if (bus.debug)
                std::fprintf(stderr, "%llu %s\n", (unsigned long long)bus.steps, status().c_str());
            ++bus.steps;
            // Live media use one rate from kernel calibration through the
            // large initramfs unpack. Android still slows at first userspace.
            if (userTickMask && !tickMask && (cs & 3) == 3)
                tickMask = userTickMask;
            bus.ticks += (bus.steps & tickMask) == 0;
            if (!cached()){
                entering=true;
                step();
            }
            if (compat32)
                ip = u32(ip);
            if (repeats && start==previousFault && cr3==previousRoot)
                repeats=0;
        } catch (Fault f) {
            fault(f.number,f.code,savedFlags,savedSp);
        } catch (const Error& e) {
            fail(e.what());
        }
    }
}

u64 LongCpu::clock() const { return group ? currentTick : bus.ticks; }

void LongCpu::fail(const std::string& reason) {
    serialize();
    ip = start;
    bus.error=reason;
    bus.stopped=true;
}

void LongCpu::fault(int number, int code, u64 savedFlags, u64 savedSp) {
    ip=start;
    flags=savedFlags;
    q[SP]=savedSp;
    // A single REP may legitimately demand hundreds of new pages.
    // Only count retries that aren't making progress in this address space.
    // A successfully retried instruction clears this streak. A user allocator
    // may remap the same address and legitimately fault on every first write.
    if (start==previousFault && previousVector==number && cr3==previousRoot &&
        (number!=14 || previousPage==cr2)) ++repeats;
    else repeats=0;
    previousFault=start;previousVector=number;previousPage=cr2;previousRoot=cr3;
#ifndef __ANDROID__
    if (bus.debug || (number!=14 && repeats<2))
        std::fprintf(stderr, "trap %d (%d) after %llu %s\n", number, code,
                     (unsigned long long)bus.steps, status().c_str());
#endif
    if (repeats>128) {
        fail("重复的来宾异常 "+std::to_string(number));return;
    }
    try {
        interrupt(number,code);
    } catch (...) {
        fail("未处理的 64 位异常 "+std::to_string(number));
    }
}

void LongCpu::slice(unsigned budget) {
#ifdef LAYER_CPU_PROFILE
    meter=(!gate && bus.desktopTurns && group && group->count==2)?bus.meter:nullptr;
    struct ResetMeter {
        profile::CpuMeter*& m;
        ~ResetMeter(){if(m)m->caught();m=nullptr;}
    } resetMeter{meter};
#endif
    enableTranslation();
    bool fastBlocks=blocks && bus.translateBlocks && !bus.debug;
#ifdef LAYER_PROFILE
    const auto before=translationStats();
#endif
    if (delivery>=0) {
        try {
            interrupt(delivery);
        } catch(Fault) {
            start=ip;
            fail("本地中断无法投递 "+std::to_string(delivery));
            return;
        }
    }
    if (reserved) release();
    while (completed<budget && !asleep && (gate || !bus.stopped)) {
        if (gate && (!(completed&15) || (fastBlocks && entering)) && gate->load(std::memory_order_relaxed)>=busRequest){
            checkpoint();
            if(group && group->interrupted)break;
        }
        if(fastBlocks && entering && !inhibit){
            if(userTickMask && !tickMask && (cs&3)==3)tickMask=userTickMask;
            unsigned left=budget-completed;
            unsigned done=accelerate(left);
            if(done){
                currentTick+=((retired&tickMask)+done)/(tickMask+1);
                completed+=done;retired+=done;
                continue;
            }
        }
        u64 oldFlags=flags, oldSp=q[SP];
        start=ip;
        if(inhibit)--inhibit;
        if(bus.debug)
            std::fprintf(stderr,"cpu%u %llu %s\n",core,(unsigned long long)retired,status().c_str());
        ++completed;++retired;
        if (userTickMask && !tickMask && (cs&3)==3)
            tickMask=userTickMask;
        currentTick+=(retired & tickMask)==0;
        try {
            LAYER_COUNT(meter,cached++);
            if (!cached()){
                LAYER_COUNT(meter,cached--);
                LAYER_COUNT(meter,slow++);
                entering=true;
                step();
            }
            if (compat32)
                ip=u32(ip);
            if (repeats && start==previousFault && cr3==previousRoot)
                repeats=0;
        } catch(Fault f){
#ifdef LAYER_CPU_PROFILE
            if(meter)meter->caught();
#endif
#ifdef LAYER_PROFILE
            ++samples.faults;
#endif
            fault(f.number,f.code,oldFlags,oldSp);
        } catch(const Error& e) {
            fail(e.what());
        }
        if (reserved) {
            bool stop=bus.stopped || (group && group->interrupted);
            release();
            if (stop) break;
        }
    }
#ifdef LAYER_PROFILE
    if(gate){
        const auto after=translationStats();
        samples.parallelBlocks+=after.entries-before.entries;
        samples.parallelLinks+=after.nativeLinks-before.nativeLinks;
    }
#endif
}
} // namespace layer

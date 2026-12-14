#include "vm.h"

namespace layer {
// CPU identity deliberately omits long mode, APIC, AVX, NX and hardware virtualization.
void Machine::cpuid() {
    if (cluster) {
        auto& cpu = *cluster->cores[cluster->selected];
        cpu.q[AX]=r[AX];cpu.q[CX]=r[CX];cpu.cpuid();
        for(int i=0;i<4;++i)r[i]=u32(cpu.q[i]);
        return;
    }
    u32 leaf = r[AX];
    r[AX] = r[BX] = r[CX] = r[DX] = 0;
    switch (leaf) {
        case 0:
            r[AX] = 4;
            r[BX] = 0x756e6547;
            r[DX] = 0x49656e69;
            r[CX] = 0x6c65746e;
            break;
        case 1:
            r[AX] = 0x00000683;
            r[BX] = (1 << 16) | (8 << 8);
            r[DX] = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) |
                    (1u << 8) | (1u << 11) | (1u << 13) | (1u << 15) | (1u << 16) | (1u << 23) |
                    (1u << 24) | (1u << 25) | (1u << 26);
            break;
        case 2:
            r[AX] = 1;
            break;
        case 0x80000000:
            r[AX] = 0x80000004;
            break;
        case 0x80000002:
            r[AX] = 0x6579614c;
            r[BX] = 0x38782072;
            r[CX] = 0x43203636;
            r[DX] = 0x00005550;
            break;
    }
}

void Machine::extended(const Prefix& p) {
    u8 op = next();
    int n = p.op32 ? 4 : 2;
    if (op >= 0x80 && op <= 0x8f) {
        u32 disp = fetch(n);
        if (test(op))
            jump(ip + disp, n);
        return;
    }
    if (op >= 0x90 && op <= 0x9f) {
        u8 m = next();
        write(decode(m, p), 1, test(op));
        return;
    }
    if (op >= 0x40 && op <= 0x4f) {
        u8 m = next();
        u32 v = read(decode(m, p), n);
        if (test(op))
            set((m >> 3) & 7, n, v);
        return;
    }
    if (op >= 0xc8 && op <= 0xcf) {
        u32 v = r[op & 7];
        r[op & 7] = (v << 24) | ((v & 0xff00) << 8) | ((v >> 8) & 0xff00) | (v >> 24);
        return;
    }
    switch (op) {
        case 0x00: {
            u8 m = next();
            auto o = decode(m, p);
            int f = (m >> 3) & 7;
            if (f <= 1)
                write(o, o.reg >= 0 ? n : 2, seg[LD + f].selector);
            else if (f <= 3) {
                u16 s = read(o, 2);
                loadSeg(f == 2 ? LD : TR, s);
                if (f == 3) {
                    u32 at = gdtr.address + (s & 0xfff8) + 5;
                    linearWrite(at, 1, linearRead(at, 1, true) | 2, true);
                }
            } else
                flag(ZF, (read(o, 2) & 0xfffc) != 0);
            break;
        }
        case 0x01: {
            u8 m = next();
            if (m == 0xf9) {
                u64 t = ticks * 16 + tscBase;
                r[AX] = u32(t);
                r[DX] = u32(t >> 32);
                r[CX] = 0;
                break;
            }
            auto o = decode(m, p);
            int f = (m >> 3) & 7;
            if (f < 4) {
                if (o.reg >= 0)
                    throw Fault{6};
                auto& range = (f & 1) ? idtr : gdtr;
                if (f & 2) {
                    range.limit = read(o, 2);
                    range.address = data(o.seg, o.offset + 2, 4) & (n == 2 ? 0xffffff : 0xffffffff);
                } else {
                    write(o, 2, range.limit);
                    put(o.seg, o.offset + 2, 4, range.address);
                }
            } else if (f == 4)
                write(o, o.reg >= 0 ? n : 2, cr0 & 0xffff);
            else if (f == 6) {
                cr0 = (cr0 & ~14u) | (read(o, 2) & 15);
                resetTranslations();
            } else if (f == 7)
                resetTranslations();
            else
                throw Fault{6};
            break;
        }
        case 0x02:
        case 0x03: {
            u8 m = next();
            auto o = decode(m, p);
            u16 s = read(o, 2);
            flag(ZF, false);
            if (!(s & 0xfffc))
                break;
            try {
                auto d = descriptor(s);
                set((m >> 3) & 7, n, op == 2 ? d.access << 8 : d.limit);
                flag(ZF, true);
            } catch (Fault f) {
                if (f.number == 14)
                    throw;
            }
            break;
        }
        case 0x06:
            cr0 &= ~8u;
            break;
        case 0x08:
        case 0x09:
            break;
        case 0x0b:
            throw Fault{6};
        case 0x0d:
        case 0x18:
        case 0x19:
        case 0x1a:
        case 0x1b:
        case 0x1c:
        case 0x1d:
        case 0x1e:
        case 0x1f: {
            u8 m = next();
            (void)decode(m, p);
            break;
        }
        case 0x20:
        case 0x21:
        case 0x22:
        case 0x23: {
            u8 m = next();
            int f = (m >> 3) & 7;
            u32* ptr = (op & 1) ? &debugRegs[f]
                       : f == 0 ? &cr0
                       : f == 2 ? &cr2
                       : f == 3 ? &cr3
                       : f == 4 ? &cr4
                                : nullptr;
            if (!ptr)
                throw Fault{6};
            if (op & 2) {
                *ptr = r[m & 7];
                if (!(op & 1))
                    resetTranslations();
            } else
                r[m & 7] = *ptr;
            break;
        }
        case 0x30:
        case 0x32: {
            bool wr = op == 0x30;
            u64 val = u64(r[DX]) << 32 | r[AX];
            switch (r[CX]) {
                case 0x10:
                    if (wr)
                        tscBase = val - ticks * 16;
                    else
                        val = tscBase + ticks * 16;
                    break;
                case 0x174:
                    if (wr)
                        msrSysCS = u32(val);
                    else
                        val = msrSysCS;
                    break;
                case 0x175:
                    if (wr)
                        msrSysSP = u32(val);
                    else
                        val = msrSysSP;
                    break;
                case 0x176:
                    if (wr)
                        msrSysIP = u32(val);
                    else
                        val = msrSysIP;
                    break;
                case 0x277:
                    if (wr)
                        pat = val;
                    else
                        val = pat;
                    break;
                case 0xc0000080:
                    if (wr)
                        efer = val;
                    else
                        val = efer;
                    break;
                default:
                    val = 0;
                    break;
            }
            if (!wr) {
                r[AX] = u32(val);
                r[DX] = u32(val >> 32);
            }
            break;
        }
        case 0x31: {
            u64 t = ticks * 16 + tscBase;
            r[AX] = u32(t);
            r[DX] = u32(t >> 32);
            break;
        }
        case 0x34: {
            if (!(msrSysCS & 0xfffc))
                throw Fault{13, 0};
            flags &= ~(IF | VM | RF);
            seg[CS] = {u16(msrSysCS & 0xfffc), 0, UINT32_MAX, 0xc09b};
            seg[SS] = {u16((msrSysCS + 8) & 0xfffc), 0, UINT32_MAX, 0xc093};
            ip = msrSysIP;
            r[SP] = msrSysSP;
            break;
        }
        case 0x35: {
            seg[CS] = {u16((msrSysCS + 16) | 3), 0, UINT32_MAX, 0xc0fb};
            seg[SS] = {u16((msrSysCS + 24) | 3), 0, UINT32_MAX, 0xc0f3};
            ip = r[DX];
            r[SP] = r[CX];
            break;
        }
        case 0xa0:
        case 0xa8:
            push(seg[op == 0xa0 ? FS : GS].selector, n);
            break;
        case 0xa1:
        case 0xa9:
            loadSeg(op == 0xa1 ? FS : GS, pop(n));
            break;
        case 0xa2:
            cpuid();
            break;
        case 0xa3:
        case 0xab:
        case 0xb3:
        case 0xbb:
        case 0xba: {
            u8 m = next();
            auto o = decode(m, p);
            int k = (m >> 3) & 7;
            i32 index = op == 0xba ? next() : signedValue(get(k, n), n);
            if (op != 0xba && o.reg < 0)
                o.offset += u32((index >> (n == 2 ? 4 : 5)) * n);
            u32 bit = 1u << (index & (8 * n - 1));
            u32 value = read(o, n);
            flag(CF, value & bit);
            int f = op == 0xba ? k - 4 : (op >> 3) & 3;
            if (f < 0)
                throw Fault{6};
            if (f)
                write(o, n, f == 1 ? value | bit : f == 2 ? value & ~bit : value ^ bit);
            break;
        }
        case 0xa4:
        case 0xa5:
        case 0xac:
        case 0xad: {
            u8 m = next();
            auto o = decode(m, p);
            int k = ((op & 1) ? r[CX] : next()) & 31;
            if (!k)
                break;
            u32 a = read(o, n), b = get((m >> 3) & 7, n);
            int w = 8 * n;
            u64 pair = (op & 8) ? (u64(b) << w) | a : (u64(a) << w) | b;
            if (n == 2)
                pair |= pair << 32;
            u32 v;
            if (op & 8) {
                flag(CF, (pair >> (k - 1)) & 1);
                v = u32(pair >> k);
            } else {
                flag(CF, (pair >> (2 * w - k)) & 1);
                v = u32((pair << k) >> w);
            }
            flag(OF, (a ^ v) & sign(n));
            szp(v, n);
            write(o, n, v);
            break;
        }
        case 0xae: {
            u8 m = next();
            int f = (m >> 3) & 7;
            auto o = decode(m, p);
            if (o.reg >= 0 || f == 7)
                break;
            if (f < 2) {
                if (f == 0) {
                    for (unsigned i = 0; i < 512; i += 4)
                        put(o.seg, o.offset + i, 4, 0);
                }
                saveFp(o, f == 1);
                for (int x = 0; x < 8; x++)
                    for (int j = 0; j < 16; j += 4) {
                        u32 off = o.offset + 160 + x * 16 + j;
                        if (f)
                            put32(&xmm[x].b[j], data(o.seg, off, 4));
                        else
                            put(o.seg, off, 4, le32(&xmm[x].b[j]));
                    }
            } else if (f == 2)
                mxcsr = read(o, 4);
            else if (f == 3)
                write(o, 4, mxcsr);
            else
                throw Fault{6};
            break;
        }
        case 0xaf: {
            u8 m = next();
            auto o = decode(m, p);
            int k = (m >> 3) & 7;
            set(k, n, imul(get(k, n), read(o, n), n));
            break;
        }
        case 0xb0:
        case 0xb1:
        case 0xc0:
        case 0xc1: {
            u8 m = next();
            auto o = decode(m, p);
            int k = (m >> 3) & 7, len = (op & 1) ? n : 1;
            u32 v = read(o, len), b = get(k, len);
            if (op >= 0xc0) {
                u32 result = alu(0, v, b, len);
                write(o, len, result);
                if (o.reg != k)
                    set(k, len, v);
            } else {
                alu(7, get(AX, len), v, len);
                if (flags & ZF)
                    write(o, len, b);
                else
                    set(AX, len, v);
            }
            break;
        }
        case 0xb2:
        case 0xb4:
        case 0xb5: {
            u8 m = next();
            auto o = decode(m, p);
            if (o.reg >= 0)
                throw Fault{6};
            u32 value = read(o, n);
            loadSeg(op == 0xb2 ? SS : op == 0xb4 ? FS : GS, u16(data(o.seg, o.offset + n, 2)));
            set((m >> 3) & 7, n, value);
            if (op == 0xb2)
                inhibit = 1;
            break;
        }
        case 0xb6:
        case 0xb7:
        case 0xbe:
        case 0xbf: {
            u8 m = next();
            auto o = decode(m, p);
            int width = 1 + (op & 1);
            u32 v = read(o, width);
            set((m >> 3) & 7, n, (op & 8) ? u32(signedValue(v, width)) : v);
            break;
        }
        case 0xb8: {
            if (p.repeat != 0xf3)
                throw Fault{6};
            const u8 m = next();
            const u32 value = read(decode(m, p), n);
            flags = (flags & ~u32(mathFlags)) | (value ? 0 : ZF);
            set((m >> 3) & 7, n, std::popcount(value));
            break;
        }
        case 0xbc:
        case 0xbd: {
            u8 m = next();
            auto o = decode(m, p);
            u32 v = read(o, n);
            flag(ZF, v == 0);
            if (v)
                set((m >> 3) & 7, n, op == 0xbc ? std::countr_zero(v) : 31 - std::countl_zero(v));
            break;
        }
        case 0xc7: {
            u8 m = next();
            auto o = decode(m, p);
            if (o.reg >= 0 || ((m >> 3) & 7) != 1)
                throw Fault{6};
            u32 lo = read(o, 4), hi = data(o.seg, o.offset + 4, 4);
            flag(ZF, lo == r[AX] && hi == r[DX]);
            if (flags & ZF) {
                write(o, 4, r[BX]);
                put(o.seg, o.offset + 4, 4, r[CX]);
            } else {
                r[AX] = lo;
                r[DX] = hi;
            }
            break;
        }
        default:
            vector(op, p);
            break;
    }
}

} // namespace layer

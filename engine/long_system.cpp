#include "vm.h"

namespace layer {
void LongCpu::extended(Pref& p) {
    u8 op = byte();
#ifdef LAYER_CPU_PROFILE
    if(meter)meter->opcode(1,p.pp(),op);
#endif
    int n = p.size();
    if (p.locked && op != 0xab && op != 0xb0 && op != 0xb1 && op != 0xb3 && op != 0xba &&
        op != 0xbb && op != 0xc0 && op != 0xc1 && op != 0xc7)
        throw Fault{6};
    if (op >= 0x80 && op <= 0x8f) {
        i32 disp = i32(fetch(4));
        if (test(op))
            ip += disp;
        return;
    }
    if (op >= 0x90 && op <= 0x9f) {
        u8 m = byte();
        auto o = decode(m, p);
        write(o, 1, test(op));
        return;
    }
    if (op >= 0x40 && op <= 0x4f) {
        u8 m = byte();
        u64 val = read(decode(m, p), n);
        putreg(p.reg(m),n,test(op)?val:reg(p.reg(m),n));
        return;
    }
    if (op >= 0xc8 && op <= 0xcf) {
        auto& v = q[(op & 7) | p.B()];
        v = n == 8 ? __builtin_bswap64(v) : __builtin_bswap32(u32(v));
        return;
    }
    switch (op) {
        case 0x00: {
            u8 m = byte();
            auto o = decode(m, p);
            int f = (m >> 3) & 7;
            if (f <= 1)
                write(o, o.k >= 0 ? n : 2, f ? tr : ldtr);
            else if (f == 2) {
                ldtr = read(o, 2);
                ldt = segmentBase(ldtr, true);
            } else if (f == 3) {
                tr = read(o, 2);
                tss = segmentBase(tr, true);
                u64 at = gdtr + (tr & 0xfff8) + 5;
                store(at, 1, mem(at, 1, true) | 2, true);
            } else
                flag(ZF, (read(o, 2) & 0xfffc) != 0);
            break;
        }
        case 0x01: {
            u8 m = byte();
            if (m==0xd0 || m==0xd1) {
                if (!wideVectors() || !(cr4&(1u<<18))) throw Fault{6};
                if (u32(q[CX])) throw Fault{13,0};
                if(m==0xd0){
                    q[AX]=xcr0;
                    q[DX]=0;
                } else {
                    u64 value=(q[DX]<<32)|u32(q[AX]);
                    if((cs&3) || !(value&1) || (value&~7ULL) || (value&6)==4)
                        throw Fault{13,0};
                    xcr0=value;
                }
                break;
            }
            if (m == 0xf8) {
                std::swap(gs, kgs);
                break;
            }
            if (m == 0xf9) {
                u64 t = clock() * 16 + tscBias;
                q[AX] = u32(t);
                q[DX] = u32(t >> 32);
                q[CX] = u32(tscAux);
                break;
            }
            if (m == 0xca || m == 0xcb) {
                flag(AC, m == 0xcb);
                break;
            }
            auto o = decode(m, p);
            int f = (m >> 3) & 7;
            if (f < 4) {
                if (o.k >= 0)
                    throw Fault{6};
                auto& address = (f & 1) ? idtr : gdtr;
                auto& limit = (f & 1) ? idtrLimit : gdtrLimit;
                if (f & 2) {
                    limit = read(o, 2);
                    address = mem(o.addr + 2, 8);
                } else {
                    write(o, 2, limit);
                    store(o.addr + 2, 8, address);
                }
            } else if (f == 4)
                write(o, o.k >= 0 ? n : 2, cr0 & 0xffff);
            else if (f == 6) {
                cr0 = (cr0 & ~14ULL) | (read(o, 2) & 15);
                reset();
            } else if (f == 7)
                reset();
            else
                throw Fault{6};
            break;
        }
        case 0x02:
        case 0x03: {
            u8 m = byte();
            auto o = decode(m, p);
            u16 s = read(o, 2);
            if (!(s & 0xfffc) || (s & 0xfff8) > gdtrLimit) {
                flag(ZF, false);
                break;
            }
            u64 hi = mem(gdtr + (s & 0xfff8), 8, true);
            u64 limit = (hi & 65535) | ((hi >> 32) & 0xf0000);
            if (hi & (1ULL << 55))
                limit = (limit << 12) | 4095;
            putreg(p.reg(m), n, op == 2 ? (hi >> 32) & 0xf0ff00 : limit);
            flag(ZF, true);
            break;
        }
        case 0x05:
            if (!(efer & 1))
                throw Fault{6};
            q[CX] = ip;
            q[11] = flags & ~u64(RF);
            ip = compat32 ? cstar : lstar;
            compat32 = false;
            cs = (star >> 32) & 0xfffc;
            ss = cs + 8;
            flags = (flags & ~sysmask & ~u64(RF)) | 2;
            break;
        case 0x07:
            compat32 = !(p.rex & 8);
            cs = u16((star >> 48) + (compat32 ? 0 : 16)) | 3;
            ss = u16((star >> 48) + 8) | 3;
            ip = compat32 ? u32(q[CX]) : q[CX];
            flags = (q[11] & 0x257fd5) | 2;
            break;
        case 0x06:
            cr0 &= ~8ULL;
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
            u8 m = byte();
            decode(m, p);
            break;
        }
        case 0x20:
        case 0x21:
        case 0x22:
        case 0x23: {
            u8 m = byte();
            int f = p.reg(m), r = (m & 7) | p.B();
            if (f == 8 && !(op & 1)) {
                if (!(op & 2))
                    q[r] = 0;
                break;
            }
            if (f >= 8)
                throw Fault{6};
            u64* ptr = op & 1   ? dr + f
                       : f == 0 ? &cr0
                       : f == 2 ? &cr2
                       : f == 3 ? &cr3
                       : f == 4 ? &cr4
                                : nullptr;
            if (!ptr)
                throw Fault{6};
            if (op & 2) {
                *ptr = q[r];
                if(ptr==&cr3)LAYER_COUNT(meter,cr3++);
                if (!(op & 1))
                    reset();
                if (ptr == &cr0) {
                    if ((cr0 & 0x80000000) && (efer & 256))
                        efer |= 1024;
                    else
                        efer &= ~1024ULL;
                }
            } else
                q[r] = *ptr;
            break;
        }
        case 0x30:
        case 0x32:
            msr(op == 0x30);
            break;
        case 0x31: {
            u64 t = clock() * 16 + tscBias;
            q[AX] = u32(t);
            q[DX] = u32(t >> 32);
            break;
        }
        case 0x34: // SYSENTER always enters a 64-bit kernel in IA-32e.
            if (!(sysCS & 0xfffc) || !(cr0 & 1))
                throw Fault{13, 0};
            compat32 = false;
            cs = sysCS & 0xfffc;
            ss = cs + 8;
            ip = sysEip;
            q[SP] = sysEsp;
            flags &= ~u64(IF | VM);
            break;
        case 0x35:
            if (!(sysCS & 0xfffc) || !(cr0 & 1) || (cs & 3))
                throw Fault{13, 0};
            compat32 = !(p.rex & 8);
            cs = u16(sysCS + (compat32 ? 16 : 32)) | 3;
            ss = cs + 8;
            ip = linear(q[DX]);
            q[SP] = linear(q[CX]);
            break;
        case 0xa0:
        case 0xa8:
            push(op == 0xa0 ? fsSel : gsSel, p.opsize ? 2 : compat32 ? 4 : 8);
            break;
        case 0xa1:
        case 0xa9:
            setSegment(op == 0xa1 ? FS : GS, pop(p.opsize ? 2 : compat32 ? 4 : 8));
            break;
        case 0xa2:
            cpuid();
            break;
        case 0xa3:
        case 0xab:
        case 0xb3:
        case 0xbb:
        case 0xba: {
            u8 m = byte();
            auto o = decode(m, p, op == 0xba);
            i64 index = op == 0xba ? byte() : sx(reg(p.reg(m), n), n);
            if (op != 0xba && o.k < 0)
                o.addr += u64((index >> (n == 2 ? 4 : n == 4 ? 5 : 6)) * n);
            u64 b = 1ULL << (index & (n * 8 - 1));
            int f = op == 0xba ? ((m >> 3) & 7) - 4 : (op >> 3) & 3;
            if (f < 0 || (p.locked && !f))
                throw Fault{6};
            auto update = [&](u64 v) { return f == 1 ? v | b : f == 2 ? v & ~b : v ^ b; };
            u64 value = p.locked ? lockedUpdate(o, n, update) : read(o, n);
            flag(CF, value & b);
            if (f && !p.locked)
                write(o, n, update(value));
            break;
        }
        case 0xa4:
        case 0xa5:
        case 0xac:
        case 0xad: {
            u8 m = byte();
            auto o = decode(m, p, !(op & 1));
            int k = ((op & 1) ? q[CX] : byte()) & (n == 8 ? 63 : 31);
            if (!k)
                break;
            u64 a = read(o, n), b = reg(p.reg(m), n);
            int w = n * 8;
            u128 pair = op & 8 ? (u128(b) << w) | a : (u128(a) << w) | b;
            if (n == 2)
                pair |= pair << 32;
            u64 v;
            if (op & 8) {
                flag(CF, (pair >> (k - 1)) & 1);
                v = u64(pair >> k);
            } else {
                flag(CF, (pair >> (2 * w - k)) & 1);
                v = u64((pair << k) >> w);
            }
            flag(OF, (a ^ v) & high(n));
            szp(v, n);
            write(o, n, v);
            break;
        }
        case 0xae: {
            u8 m = byte();
            int f = (m >> 3) & 7;
            auto o = decode(m, p);
            if (o.k >= 0) {
                if (p.rep == 0xf3 && f < 4) {
                    u64& regbase = (f & 1) ? gs : fs;
                    if (f & 2)
                        regbase = read(o, n);
                    else
                        write(o, n, regbase);
                } else if (f < 5)
                    throw Fault{6};
            } else if (f < 2)
                fx(o.addr, f);
            else if (f == 2)
                mxcsr = read(o, 4);
            else if (f == 3)
                write(o, 4, mxcsr);
            else if (f==4 || f==5)
                xstate(o.addr, f==5);
            else if (f == 7)
                // CLFLUSH checks the addressed page. This single CPU has
                // coherent guest memory and no separate data-cache copy.
                (void)translate(o.addr, false);
            else
                throw Fault{6};
            break;
        }
        case 0xaf: {
            u8 m = byte();
            auto o = decode(m, p);
            int k = p.reg(m);
            putreg(k, n, imul(reg(k, n), read(o, n), n));
            break;
        }
        case 0xb0:
        case 0xb1:
        case 0xc0:
        case 0xc1: {
            u8 m = byte();
            auto o = decode(m, p);
            int k = p.reg(m), len = op & 1 ? n : 1;
            u64 b = reg(k, len);
            if (p.locked) {
                if (op >= 0xc0) {
                    u64 old = lockedUpdate(o, len, [&](u64 a) { return alu(0, a, b, len); });
                    putreg(k, len, old);
                } else {
                    const u64 expected = reg(AX, len);
                    u64 old = lockedUpdate(o, len, [&](u64 a) { return a == expected ? b : a; });
                    alu(7, expected, old, len);
                    if (old != expected)
                        putreg(AX, len, old);
                }
                break;
            }
            u64 v = read(o, len);
            if (op >= 0xc0) {
                u64 result = alu(0, v, b, len);
                // A COW write may fault. Retire the source register only after
                // the write has succeeded, so a restart sees the original addend.
                write(o, len, result);
                if (o.k != k)
                    putreg(k, len, v);
            } else {
                alu(7, reg(AX, len), v, len);
                if (flags & ZF)
                    write(o, len, b);
                else
                    putreg(AX, len, v);
            }
            break;
        }
        case 0xb6:
        case 0xb7:
        case 0xbe:
        case 0xbf: {
            u8 m = byte();
            auto o = decode(m, p);
            int width = 1 + (op & 1);
            u64 v = read(o, width);
            putreg(p.reg(m), n, op & 8 ? u64(sx(v, width)) : v);
            break;
        }
        case 0xb8: {
            if (p.rep != 0xf3)
                throw Fault{6};
            const u8 m = byte();
            const u64 value = read(decode(m, p), n);
            flags = (flags & ~u64(mathFlags)) | (value ? 0 : ZF);
            putreg(p.reg(m), n, std::popcount(value));
            break;
        }
        case 0xbc:
        case 0xbd: {
            u8 m = byte();
            auto o = decode(m, p);
            u64 v = read(o, n);
            flag(ZF, v == 0);
            if (v)
                putreg(p.reg(m), n, op == 0xbc ? std::countr_zero(v) : 63 - std::countl_zero(v));
            break;
        }
        case 0xc7: {
            u8 m = byte();
            auto o = decode(m, p);
            if (o.k >= 0 || ((m >> 3) & 7) != 1)
                throw Fault{6};
            int w = n == 8 ? 8 : 4;
            if (w == 8 && (o.addr & 15))
                throw Fault{13, 0};
            if (p.locked)
                serialize();
            // Both halves require write access even on a failed comparison.
            // Probe the whole operand before either half can be modified.
            (void)translate(o.addr, true);
            (void)translate(o.addr + w * 2 - 1, true);
            u64 lo = read(o, w), hi = mem(o.addr + w, w);
            flag(ZF, lo == reg(AX, w) && hi == reg(DX, w));
            if (flags & ZF) {
                write(o, w, q[BX]);
                store(o.addr + w, w, q[CX]);
            } else {
                putreg(AX, w, lo);
                putreg(DX, w, hi);
            }
            break;
        }
        default:
            vector(op, p);
            break;
    }
}

Xmm LongCpu::vread(Arg o, int n) {
    if (o.k >= 0)
        return xmm[o.k];
    Xmm v{};
    if (n == 4)
        v.put<u32>(0, u32(mem(o.addr, 4)));
    else {
        v.put<u64>(0, mem(o.addr, 8));
        if (n == 16)
            v.put<u64>(1, mem(o.addr + 8, 8));
    }
    return v;
}

void LongCpu::vwrite(Arg o, const Xmm& v, int n) {
    if (o.k >= 0) {
        for (int i = 0; i < n; i++)
            xmm[o.k].b[i] = v.b[i];
    } else {
        // Neither the first half of a vector nor a device write may be
        // visible if the second page faults. Check in guest address order.
        if (n == 16 && (o.addr & 4095) > 4080) {
            (void)translate(o.addr, true);
            (void)translate((o.addr & ~4095ULL) + 4096, true);
        }
        store(o.addr, std::min(8, n), v.get<u64>());
        if (n == 16)
            store(o.addr + 8, 8, v.get<u64>(1));
    }
}
} // namespace layer

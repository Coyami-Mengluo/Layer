#include "arm64.h"
#include "vm.h"
#include <algorithm>
#include <cstdio>
#include <sstream>

namespace layer {
std::string Arm64::status() const {
    std::ostringstream out;
    out << std::hex << (!(ps & A32) ? "A64" : (ps & Thumb) ? "Thumb" : "A32")
        << " PC=" << here << " op=" << last << " PSTATE=" << ps << " elr=" << elr
        << " esr=" << esr << " far=" << far << " SP=" << ((ps & A32) ? x[13] : regsp(31))
        << " LR=" << ((ps & A32) ? x[14] : x[30]);
    for (unsigned i = 0; i < 31; i++)
        out << " x" << std::dec << i << "=" << std::hex << x[i];
    return out.str();
}

void Arm64::unsupported(const char* reason) const {
    std::ostringstream s;
    s << (!(ps & A32) ? "ARM64" : (ps & Thumb) ? "Thumb" : "ARM32")
      << " · " << reason << " @ " << std::hex << here << " (" << last << ")";
    throw Error(s.str());
}

void Arm64::flags(u64 a, u64 b, u64 result, bool wide) {
    u64 bit = wide ? 1ULL << 63 : 1ULL << 31;
    ps = (ps & ~NZCV) | ((result & bit) ? N : 0) | ((wide ? result : u32(result)) ? 0 : Z) |
         ((((a & b) | ((a | b) & ~result)) & bit) ? C : 0) | (((~(a ^ b) & (a ^ result)) & bit) ? V : 0);
}

bool Arm64::cond(unsigned c) const {
    // Four status bits, sixteen predicates. Resolve the ordinary/inverse
    // pairs at compile time, including both unconditional encodings.
    static constexpr auto predicates=[]{
        std::array<u16,16> rows{};
        for(unsigned i=0;i<16;++i){
            bool n=i&8,z=i&4,carry=i&2,v=i&1;
            const bool pairs[]={z,carry,n,v,carry && !z,n==v,n==v && !z};
            rows[i]=0xc000;
            for(unsigned j=0;j<7;++j)
                rows[i]|=1u<<(2*j+!pairs[j]);
        }
        return rows;
    }();
    return (predicates[ps>>28]>>c)&1;
}

// The production loop and the single-instruction checker share one decoder.
// Keep its common integer operations in the fetch loop. Device access, FP,
// vector and system operations remain separate helpers.
[[gnu::always_inline]] inline void Arm64::execute(u32 i) {
    unsigned d = i & 31, n = (i >> 5) & 31, rm = (i >> 16) & 31, ra = (i >> 10) & 31,
             cls = (i >> 25) & 15;
    bool wide = i >> 31, sub = i & (1u << 30), update = i & (1u << 29);
    unsigned width = wide ? 64 : 32, opcode = (i >> 29) & 3;
    auto reg = [&](unsigned r) { return wide ? get(r) : u32(get(r)); };
    auto shift = [&](u64 v, unsigned kind, unsigned amount) -> u64 {
        amount &= width - 1;
        switch (kind) {
            case 0:
                return v << amount;
            case 1:
                return v >> amount;
            case 2:
                return wide ? u64(i64(v) >> amount) : u32(i32(v) >> amount);
            default:
                return wide ? std::rotr(v, int(amount)) : std::rotr(u32(v), int(amount));
        }
    };
    auto arithmetic = [&](u64 a, u64 b, bool carry, bool useSp) {
        if (sub)
            b = ~b;
        u64 result = a + b + carry;
        if (update)
            flags(a, b, result, wide);
        if (useSp && !update)
            setsp(d, result, wide);
        else
            set(d, result, wide);
    };
    auto logical = [&](u64 b, bool useSp) {
        u64 a = reg(n);
        u64 result = opcode == 1 ? (a | b) : opcode == 2 ? (a ^ b) : (a & b);
        if (opcode == 3)
            ps = (ps & ~NZCV) | ((result & (1ULL << (width - 1))) ? N : 0) |
                 ((result & mask(width)) ? 0 : Z);
        if (useSp && opcode != 3)
            setsp(d, result, wide);
        else
            set(d, result, wide);
    };
    if ((cls & 5) == 4) {
        memory(i);
        return;
    }
    if ((cls & 5) == 5 && cls != 5 && cls != 13) {
        vector(i);
        return;
    }
    if (cls == 10 || cls == 11) {
        if ((i & 0x7c000000) == 0x14000000) {
            if (wide)
                x[30] = pc;
            pc = here + sign(i, 26) * 4;
        } else if ((i & 0xff000000) == 0x54000000) {
            if (cond(i & 15))
                pc = here + sign(i >> 5, 19) * 4;
        } else if ((i & 0x7e000000) == 0x34000000) {
            if (bool(reg(d)) == bool(i & (1 << 24)))
                pc = here + sign(i >> 5, 19) * 4;
        } else if ((i & 0x7e000000) == 0x36000000) {
            unsigned bit = (wide ? 32 : 0) | ((i >> 19) & 31);
            if (bool(get(d) & (1ULL << bit)) == bool(i & (1 << 24)))
                pc = here + sign(i >> 5, 14) * 4;
        } else if ((i & 0xff9ffc1f) == 0xd61f0000) {
            auto dest = get(n);
            if (((i >> 21) & 3) == 1)
                x[30] = pc;
            pc = dest;
        } else
            system(i);
        return;
    }
    if (cls == 8 || cls == 9) {
        unsigned s = (i >> 10) & 63, r = (i >> 16) & 63;
        switch ((i >> 23) & 7) {
            case 0:
            case 1: {
                i64 off = sign((((i >> 5) & 0x7ffff) << 2) | opcode, 21);
                set(d, wide ? (here & pageMask) + off * 4096 : here + off);
                break;
            }
            case 2:
                arithmetic(regsp(n), u64((i >> 10) & 4095) << ((i & (1 << 22)) ? 12 : 0), sub, true);
                break;
            case 4: {
                unsigned val = ((i >> 16) & 64) | (~s & 63);
                if (val < 2)
                    unsupported("logical mask");
                unsigned bits = 1u << (31 - std::countl_zero(val));
                r &= bits - 1;
                u64 pat = mask((s & (bits - 1)) + 1);
                for (unsigned k = bits; k < width; k *= 2)
                    pat |= pat << k;
                logical(shift(pat, 3, r), true);
                break;
            }
            case 5: {
                unsigned amt = ((i >> 21) & 3) * 16;
                u64 val = u64((i >> 5) & 65535) << amt;
                if (opcode == 0)
                    val = ~val;
                else if (opcode == 3)
                    val |= get(d) & ~(65535ULL << amt);
                set(d, val, wide);
                break;
            }
            case 6: {
                if (r >= width || s >= width)
                    unsupported("bitfield");
                unsigned pos = r <= s ? 0 : width - r;
                unsigned len = r <= s ? s - r + 1 : s + 1;
                u64 part = (reg(n) >> (r <= s ? r : 0)) & mask(len);
                u64 value = (opcode == 0 ? u64(sign(part, len)) : part) << pos;
                if (opcode == 1)
                    value |= get(d) & ~(mask(len) << pos);
                set(d, value, wide);
                break;
            }
            case 7:
                if (s >= width)
                    unsupported("extract");
                set(d, (reg(rm) >> s) | (s ? reg(n) << (width - s) : 0), wide);
                break;
            default:
                unsupported("data immediate");
        }
        return;
    }
    if (cls == 5) {
        unsigned amount = (i >> 10) & 63, kind = (i >> 22) & 3;
        if (!(i & (1 << 24))) {
            u64 b = shift(reg(rm), kind, amount);
            logical((i & (1 << 21)) ? ~b : b, false);
        } else if (i & (1 << 21)) {
            unsigned bits = 8 << ((i >> 13) & 3);
            u64 value = (i & (1 << 15)) ? u64(sign(get(rm), bits)) : get(rm) & mask(bits);
            arithmetic(regsp(n), value << ((i >> 10) & 7), sub, true);
        } else
            arithmetic(reg(n), shift(reg(rm), kind, amount), sub, false);
        return;
    }
    if (cls == 13) {
        u64 a = reg(n), b = reg(rm);
        unsigned c = (i >> 12) & 15;
        unsigned kind = (i >> 21) & 7;
        if (i & (1 << 24)) {
            u64 p;
            switch (kind) {
                case 0:
                    p = a * b;
                    break;
                case 1:
                    p = u64(i64(i32(a)) * i32(b));
                    break;
                case 2:
                    set(d, u64((__int128(i64(a)) * i64(b)) >> 64));
                    return;
                case 5:
                    p = u64(u32(a)) * u32(b);
                    break;
                case 6:
                    set(d, u64((static_cast<unsigned __int128>(a) * b) >> 64));
                    return;
                default:
                    unsupported("multiply");
            }
            set(d, (i & (1 << 15)) ? reg(ra) - p : reg(ra) + p, wide);
            return;
        }
        switch (kind) {
            case 0:
                arithmetic(a, b, ps & C, false);
                return;
            case 2:
                if (cond(c)) {
                    if (i & (1 << 11))
                        b = rm;
                    if (sub)
                        b = ~b;
                    flags(a, b, a + b + sub, wide);
                } else
                    ps = (ps & ~NZCV) | (d << 28);
                return;
            case 4:
                set(d, cond(c) ? a : ((sub ? ~b : b) + ((i >> 10) & 1)), wide);
                return;
            case 6: {
                unsigned k = (i >> 10) & 63;
                if (!sub) {
                    if (k == 2)
                        set(d, b ? a / b : 0, wide);
                    else if (k == 3) {
                        i64 left = sign(a, width), right = sign(b, width);
                        set(d, right == 0 ? 0 : right == -1 ? 0ULL - left : u64(left / right), wide);
                    } else if (k >= 8 && k <= 11)
                        set(d, shift(a, k - 8, unsigned(b)), wide);
                    else if (k >= 16 && k <= 23) {
                        u32 acc = u32(a);
                        u64 val = b;
                        unsigned bytes = 1u << (k & 3);
                        u32 poly = (k & 4) ? 0x82f63b78u : 0xedb88320u;
                        for (unsigned j = 0; j < bytes; ++j) {
                            acc ^= u8(val >> (j * 8));
                            for (unsigned bit = 0; bit < 8; ++bit)
                                acc = (acc & 1) ? ((acc >> 1) ^ poly) : (acc >> 1);
                        }
                        set(d, acc, false);
                    } else
                        unsupported("two source");
                } else {
                    u64 v = 0;
                    switch (k) {
                        case 0:
                            for (unsigned j = 0; j < width; j++)
                                v = (v << 1) | ((a >> j) & 1);
                            break;
                        case 1:
                            v = ((a & 0xff00ff00ff00ff00ULL) >> 8) | ((a & 0x00ff00ff00ff00ffULL) << 8);
                            break;
                        case 2:
                            v = __builtin_bswap32(u32(a)) | (u64(__builtin_bswap32(u32(a >> 32))) << 32);
                            break;
                        case 3:
                            v = __builtin_bswap64(a);
                            break;
                        case 4:
                            v = wide ? std::countl_zero(a) : std::countl_zero(u32(a));
                            break;
                        case 5:
                            if (a & (1ULL << (width - 1)))
                                a = ~a;
                            v = (wide ? std::countl_zero(a) : std::countl_zero(u32(a))) - 1;
                            break;
                        default:
                            unsupported("one source");
                    }
                    set(d, v, wide);
                }
                return;
            }
        }
    }
    unsupported("instruction");
}

void Arm64::step(u32 i) { execute(i); }

void Arm64::advance(unsigned instructions) {
    // Use the instruction counter as the sub-tick phase. No separate phase
    // needs to be restored after a checkpoint. SMP has its own scheduler.
    m.ticks += (instructions + (m.steps & ((1u << tickShift) - 1))) >> tickShift;
    m.steps += instructions;
}

u64 Arm64::runCore(unsigned budget) {
    // The worker and its stack own the read-side lock for this slice.
    // Destruction must also release it on an interpreter exception.
    std::shared_lock<std::shared_mutex> access;
    if (primary || smp) {
        access = std::shared_lock(lead().bus);
        execution = &access;
    }
    struct Leave {
        Arm64& cpu;
        ~Leave() { cpu.execution = nullptr; }
    } leave{*this};
    syncTlbShootdown();
    nextIrq = 0;
    u64 codeKey = 0;
    u32 codeEpoch = 0, codeOffset = 0;
    u64 completed = 0;
    u64 yieldAt = 2048;
    const bool single = !primary && !smp;
    while (budget && !m.stopped && (!single || !m.halted) && isOnline.load(std::memory_order_relaxed)) {
        if (!single && completed >= yieldAt) {
            access.unlock();
            access.lock();
            yieldAt = completed + 2048;
            syncTlbShootdown();
            if (m.stopped) break;
        }
        if (wfi.load(std::memory_order_relaxed)) {
            if (irq() == 1023)
                break;
            wfi.store(false, std::memory_order_relaxed);
        }
        if (!(ps & 128) && (single ? m.ticks >= nextIrq : (sgiPending.load(std::memory_order_relaxed) || m.ticks >= nextIrq)))
            checkIrq();
        here = pc;
        if (ps & A32) {
            ++completed;
            if (single) advance(1);
            --budget;
            run32();
            continue;
        }
        u64 key = (pc & (pageMask | 3)) | (ps & 4);
        if (codeKey != key || codeEpoch != epoch) {
            if (!codePage(pc, codeOffset)) {
                ++completed;
                if (single) advance(1);
                --budget;
                continue;
            }
            codeEpoch = epoch;
            codeKey = key;
        }
        if (m.translateBlocks && !trace && budget >= 2) {
            unsigned slice = single ? budget : std::min(budget, 2048u);
            if (!(ps & 128) && nextIrq > m.ticks && nextIrq - m.ticks <= slice) {
                u64 distance = ((nextIrq - m.ticks) << tickShift) - (m.steps & ((1u << tickShift) - 1));
                slice = unsigned(std::min<u64>(slice, distance));
            }
            if (slice >= 2) {
                unsigned done = runJit(codeOffset, slice);
                if (done) {
                    completed += done;
                    if (single) advance(done);
                    budget = done >= budget ? 0 : budget - done;
                    continue;
                }
            }
        }
        ++completed;
        if (single) advance(1);
        --budget;
        last = u32(readRam(codeOffset + (pc & 4095), 4));
        pc += 4;
        if (trace)
            std::fprintf(stderr, "%llu %016llx %08x %016llx %016llx %016llx %08x\n",
                         (unsigned long long)m.steps, (unsigned long long)here, last,
                         (unsigned long long)x[0], (unsigned long long)x[1],
                         (unsigned long long)x[2], ps);
        execute(last);
    }
    return single ? 0 : completed;
}
} // namespace layer

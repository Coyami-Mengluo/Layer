#include "arm64.h"
#include "vm.h"

namespace layer {
namespace {
constexpr unsigned sys(unsigned o, unsigned a, unsigned n, unsigned m, unsigned b) {
    return o << 14 | a << 11 | n << 7 | m << 3 | b;
}
} // namespace

u64 Arm64::sysread(unsigned op) {
    switch (op) {
        case sys(3, 0, 0, 0, 0):
            return 0x410fd034; // Cortex-A53
        case sys(3, 0, 0, 0, 5):
            return 0x80000000ULL | coreId;
        case sys(3, 0, 0, 4, 0):
            return lead().compat32 ? 0x12 : 0x11; // EL1 stays AArch64
        case sys(3, 0, 0, 7, 0):
            return 5; // MMFR0, 48 bit PA
        case sys(3, 3, 0, 0, 1):
            return 0x8444c004; // CTR
        case sys(3, 3, 0, 0, 7):
            return 4; // DCZID
        case sys(3, 1, 0, 0, 0):
            return 0x701fe01a;
        case sys(3, 0, 1, 0, 0):
            return sctlr;
        case sys(3, 0, 1, 0, 2):
            return cpacr;
        case sys(3, 0, 2, 0, 0):
            return ttbr[0];
        case sys(3, 0, 2, 0, 1):
            return ttbr[1];
        case sys(3, 0, 2, 0, 2):
            return tcr;
        case sys(3, 0, 4, 0, 0):
            return spsr;
        case sys(3, 0, 4, 0, 1):
            return elr;
        case sys(3, 0, 4, 1, 0):
            return sp[0];
        case sys(3, 0, 4, 2, 0):
            return ps & 1;
        case sys(3, 0, 4, 2, 2):
            return ps & 12;
        case sys(3, 3, 4, 2, 0):
            return ps & NZCV;
        case sys(3, 3, 4, 2, 1):
            return ps & 0x3c0;
        case sys(3, 3, 4, 4, 0):
            return fpcr;
        case sys(3, 3, 4, 4, 1):
            return fpsr;
        case sys(3, 0, 5, 2, 0):
            return esr;
        case sys(3, 0, 6, 0, 0):
            return far;
        case sys(3, 0, 7, 4, 0):
            return par;
        case sys(3, 0, 10, 2, 0):
            return mair;
        case sys(3, 0, 12, 0, 0):
            return vbar;
        case sys(3, 0, 12, 1, 0):
            return irq() != 1023 ? 128 : 0;
        case sys(3, 0, 13, 0, 1):
            return context;
        case sys(3, 0, 13, 0, 4):
            return tpidr[2];
        case sys(3, 3, 13, 0, 2):
            return tpidr[0];
        case sys(3, 3, 13, 0, 3):
            return tpidr[1];
        case sys(3, 0, 14, 1, 0):
            return cntkctl;
        case sys(3, 3, 14, 0, 0):
            return hz;
        case sys(3, 3, 14, 0, 1):
        case sys(3, 3, 14, 0, 2):
            return m.ticks;
    }
    if ((op & ~15) == sys(3, 3, 14, 2, 0)) {
        const Timer& t = timers[(op >> 3) & 1];
        switch (op & 7) {
            case 0:
                return u32(t.compare - m.ticks);
            case 1:
                return t.ctl | (m.ticks >= t.compare ? 4 : 0);
            case 2:
                return t.compare;
        }
    }
    return 0;
}

void Arm64::syswrite(unsigned op, u64 value) {
    if ((op & ~15) == sys(3, 3, 14, 2, 0)) {
        nextIrq = 0;
        Timer& t = timers[(op >> 3) & 1];
        switch (op & 7) {
            case 0:
                t.compare = m.ticks + i32(value);
                break;
            case 1:
                t.ctl = u32(value) & 3;
                break;
            case 2:
                t.compare = value;
                break;
        }
        return;
    }
    switch (op) {
        case sys(3, 0, 1, 0, 0):
            sctlr = value;
            invalidate();
            break;
        case sys(3, 0, 1, 0, 2):
            cpacr = value;
            break;
        case sys(3, 0, 2, 0, 0):
        case sys(3, 0, 2, 0, 1):
            ttbr[op & 1] = value;
            invalidate();
            break;
        case sys(3, 0, 2, 0, 2):
            tcr = value;
            invalidate();
            break;
        case sys(3, 0, 4, 0, 0):
            spsr = value;
            break;
        case sys(3, 0, 4, 0, 1):
            elr = value;
            break;
        case sys(3, 0, 4, 1, 0):
            sp[0] = value;
            break;
        case sys(3, 0, 4, 2, 0):
            ps = (ps & ~1u) | (value & 1);
            break;
        case sys(3, 3, 4, 2, 0):
            ps = (ps & ~NZCV) | (value & NZCV);
            break;
        case sys(3, 3, 4, 2, 1):
            ps = (ps & ~0x3c0u) | (value & 0x3c0);
            break;
        case sys(3, 3, 4, 4, 0):
            fpcr = u32(value);
            break;
        case sys(3, 3, 4, 4, 1):
            fpsr = u32(value);
            break;
        case sys(3, 0, 5, 2, 0):
            esr = value;
            break;
        case sys(3, 0, 6, 0, 0):
            far = value;
            break;
        case sys(3, 0, 7, 4, 0):
            par = value;
            break;
        case sys(3, 0, 10, 2, 0):
            mair = value;
            break;
        case sys(3, 0, 12, 0, 0):
            vbar = value & ~2047ULL;
            break;
        case sys(3, 0, 13, 0, 1):
            context = value;
            break;
        case sys(3, 0, 13, 0, 4):
            tpidr[2] = value;
            break;
        case sys(3, 3, 13, 0, 2):
            tpidr[0] = value;
            break;
        case sys(3, 3, 13, 0, 3):
            tpidr[1] = value;
            break;
        case sys(3, 0, 14, 1, 0):
            cntkctl = u32(value);
            break;
        default:
            break;
    }
}

void Arm64::system(u32 i) {
    if (i == 0xd69f03e0) {
        if (!el1())
            unsupported("eret");
        pc = elr;
        ps = u32(spsr);
        if (ps & A32) {
            if (!lead().compat32 || (ps & 31) != A32 || (ps & (1u << 9)))
                unsupported("AArch32 execution state");
            // A compat signal handler can carry the Thumb interworking
            // marker in bit zero. Execution state comes from SPSR on ERET.
            pc = u32(pc) & ((ps & Thumb) ? ~1u : ~3u);
        }
        clearExclusive();
        return;
    }
    if ((i & 0xff000000) == 0xd4000000) {
        if ((i & 0xffe0001f) == 0xd4000001) {
            exception(0x56000000 | ((i >> 5) & 65535), 0, pc);
            return;
        }
        if (((i & 0xffe0001f) == 0xd4000002 || (i & 0xffe0001f) == 0xd4000003) && el1()) {
            switch (u32(x[0])) {
                case 0x84000000:
                    x[0] = 2;
                    break; // PSCI 0.2
                case 0x84000002: { // CPU_OFF
                    auto guard = lockDevice();
                    clearExclusive();
                    x[0] = 0;
                    isOnline.store(false, std::memory_order_release);
                    break;
                }
                case 0x84000003: // CPU_ON (32-bit)
                case 0xc4000003: // CPU_ON (64-bit)
                    x[0] = psciCpuOn(x[1], x[2], x[3]);
                    break;
                case 0x84000004: // AFFINITY_INFO (32-bit)
                case 0xc4000004: // AFFINITY_INFO (64-bit)
                    x[0] = psciAffinityInfo(x[1]);
                    break;
                case 0x8400000a: // PSCI_FEATURES
                    switch (u32(x[1])) {
                        case 0x84000000: case 0x84000002: case 0x84000003: case 0xc4000003:
                        case 0x84000004: case 0xc4000004: case 0x84000008: case 0x84000009:
                        case 0x8400000a:
                            x[0] = 0;
                            break;
                        default:
                            x[0] = ~0ULL;
                    }
                    break;
                case 0x84000008:
                case 0x84000009: {
                    auto guard = lockDevice();
                    m.reboot = u32(x[0]) == 0x84000009;
                    m.stopped = true;
                    break;
                }
                case 0x80000000:
                    x[0] = 0x10000;
                    break;
                default:
                    x[0] = ~0ULL;
            }
            return;
        }
        if ((i & 0xffe0001f) == 0xd4200000) {
            exception(0xf2000000 | ((i >> 5) & 65535), 0, here);
            return;
        }
        unsupported("exception instruction");
    }
    unsigned op = (i >> 5) & 65535, r = i & 31;
    unsigned o = op >> 14, n = (op >> 7) & 15, a = (op >> 11) & 7, b = op & 7, k = (op >> 3) & 15;
    if (o >= 2) {
        if (!el1() && a != 3) {
            exception(0, 0, here);
            return;
        }
        if (i & (1u << 21))
            set(r, sysread(op));
        else
            syswrite(op, get(r));
        return;
    }
    if (o == 0) {
        if (n == 4 && el1()) {
            if (b == 6)
                ps |= k << 6;
            else if (b == 7)
                ps &= ~(k << 6);
            else if (b == 5)
                ps = (ps & ~1u) | (k & 1);
        }
        if (n == 3 && b == 2)
            clearExclusive();
        if (i == 0xd503207f)
            sleep();
        return;
    }
    if (op == sys(1, 3, 7, 4, 1)) {
        u64 address = get(r) & ~63ULL;
        for (unsigned j = 0; j < 64; j += 8)
            if (!store(address + j, 8, 0))
                return;
    } else if (n == 8 && el1())
        broadcastTlbInvalidate();
    else if (n == 7 && k == 8 && el1()) {
        auto status = probe(get(r), b & 1 ? Write : Read, b & 2);
        par = status.fault ? 1 | (status.fault << 1) : status.address & pageMask;
    }
}
} // namespace layer

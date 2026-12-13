#include "arm64.h"
#include "vm.h"
#include <algorithm>

namespace layer {
// VIRTIO 1.x MMIO transport. The ring addresses are physical addresses,
// including this board's RAM base. The PCI and MMIO paths share block I/O.
u32 Arm64::diskRead(unsigned index, u32 offset, unsigned size) {
    auto& d = m.blocks.devices[index];
    auto& bus = disks[index];
    if (offset == 0)
        return 0x74726976;
    if (offset == 4)
        return 2;
    if (offset == 8)
        return d.disk ? 2 : 0;
    if (offset == 12)
        return 0x5259414c;
    if (!d.disk)
        return 0;
    if (offset >= 0x100 && offset < 0x12c && size <= 4)
        return d.read(u8(20 + offset - 0x100), int(size));
    switch (offset) {
        case 0x10:
            return bus.bank == 0 ? d.offered() : bus.bank == 1 ? 1 : 0;
        case 0x34:
            return !bus.selector ? BlockBus::capacity : 0;
        case 0x44:
            return !bus.selector && bus.ready;
        case 0x60:
            return d.isr;
        case 0x70:
            return d.status;
        default:
            return 0;
    }
}

void Arm64::diskWrite(unsigned index, u32 offset, u32 value) {
    auto& d = m.blocks.devices[index];
    auto& bus = disks[index];
    if (!d.disk)
        return;
    switch (offset) {
        case 0x14:
            bus.bank = value;
            break;
        case 0x20:
            if (d.status & 8)
                break;
            if (!bus.driverBank)
                d.features = value;
            if (bus.driverBank == 1)
                bus.high = value;
            break;
        case 0x24:
            bus.driverBank = value;
            break;
        case 0x30:
            bus.selector = value;
            break;
        case 0x38:
            if (!bus.ready && !bus.selector)
                bus.count = value;
            break;
        case 0x44:
            if (!bus.selector)
                bus.ready = value == 1;
            break;
        case 0x50:
            if (value == 0 && bus.ready && (d.status & 0xcc) == 12)
                d.submit(m.ram, base, bus.desc, bus.driver, bus.device, bus.count);
            break;
        case 0x64:
            d.isr &= u8(~value);
            break;
        case 0x70:
            if (!value) {
                bus = Transport{};
                d.status = d.isr = 0;
                d.used = d.last = 0;
                d.features = 0;
            } else {
                d.status = u8(value);
                if (bus.high != 1 || (d.features & ~d.offered()))
                    d.status &= ~8;
            }
            break;
        default:
            if (!bus.ready && !bus.selector && offset >= 0x80 && offset <= 0xa4 && !(offset & 11)) {
                u64& target = offset < 0x90 ? bus.desc : offset < 0xa0 ? bus.driver : bus.device;
                unsigned shift = (offset & 4) * 8;
                target = (target & ~(0xffffffffULL << shift)) | (u64(value) << shift);
            }
    }
}

void Arm64::type(const std::string& text) {
    for (auto c : text)
        if (input.size() < 4096)
            input.push_back(u8(c));
    if (!input.empty())
        m.halted = false;
}

void Arm64::key(int scan, bool down) {
    keyboard.key(scan, down, m.ram);
}

u32 Arm64::rtcNow() const {
    return rtcLoad + u32((m.ticks - rtcStart) / hz);
}

void Arm64::scheduleAlarm(bool cleared) {
    u64 seconds = rtcMatch - rtcNow();
    if (!seconds && cleared)
        seconds = 1ULL << 32;
    rtcDeadline = m.ticks - (m.ticks - rtcStart) % hz + seconds * hz;
}

// Devices are synchronous. Until the next timer deadline only an MMIO
// operation or new input between runs can make another interrupt visible.
void Arm64::checkIrq() {
    if (irq() != 1023) {
        exception(0, 0, pc, true);
        return;
    }
    nextIrq = rtcEnabled && rtcDeadline > m.ticks ? rtcDeadline : UINT64_MAX;
    for (const auto& t : timers)
        if ((t.ctl & 3) == 1 && t.compare > m.ticks)
            nextIrq = std::min(nextIrq, t.compare);
}

unsigned Arm64::irq() const {
    if (!(dist & 3) || !(ctl & 3))
        return 1023;
    u64 bits = pending;
    for (unsigned j = 0; j < 2; j++)
        if (m.blocks.devices[j].isr)
            bits |= 1ULL << (48 + j);
    if (keyboard.irq() >= 0)
        bits |= 1ULL << 50;
    if (m.blocks.tablet.irq() >= 0)
        bits |= 1ULL << 51;
    if (!input.empty() && (uart[14] & 0x50))
        bits |= 1ULL << 33;
    if (rtcEnabled && m.ticks >= rtcDeadline)
        bits |= 1ULL << 34;
    for (unsigned n = 0; n < 2; n++)
        if ((timers[n].ctl & 3) == 1 && m.ticks >= timers[n].compare)
            bits |= 1ULL << (n ? 27 : 30);
    bits &= enable & ~active;
    if (!bits)
        return 1023;
    unsigned best = 1023, pri = pmr;
    while (bits) {
        unsigned id = std::countr_zero(bits);
        bits &= bits - 1;
        if (priority[id] < pri) {
            best = id;
            pri = priority[id];
        }
    }
    return best;
}

void Arm64::sleep() {
    if (irq() != 1023)
        return;
    u64 until = m.ticks + hz / 100;
    if (rtcEnabled && rtcDeadline > m.ticks)
        until = std::min(until, rtcDeadline);
    for (const auto& t : timers)
        if ((t.ctl & 3) == 1 && t.compare > m.ticks)
            until = std::min(until, t.compare);
    if (m.cooperative) {
        m.idleTicks += (until - m.ticks) * Machine::normalIdle / (hz / 100);
        if (m.idleTicks >= m.idleQuantum)
            m.halted = true;
    }
    m.ticks = until;
}

u32 Arm64::readDevice(u64 addr, unsigned size) {
    nextIrq = 0;
    if (addr - rtcBase < 0x1000) {
        u32 a = u32(addr - rtcBase);
        static constexpr u8 ids[] = {0x31, 0x10, 4, 0, 0x0d, 0xf0, 5, 0xb1};
        if (a >= 0xfe0)
            return ids[(a - 0xfe0) / 4];
        switch (a) {
            case 0:
                return rtcNow();
            case 4:
                return rtcMatch;
            case 8:
                return rtcLoad;
            case 12:
                return 1;
            case 16:
                return rtcEnabled;
            case 20:
                return m.ticks >= rtcDeadline;
            case 24:
                return rtcEnabled && m.ticks >= rtcDeadline;
            default:
                return 0;
        }
    }
    if (addr - 0xa002000 < 8192)
        return ((addr & 4096) ? m.blocks.tablet : keyboard).mmioRead(u32(addr & 4095), size);
    if (addr - 0xa000000 < 8192)
        return diskRead((addr >> 12) & 1, u32(addr & 4095), size);
    if (addr - uartBase < 0x1000) {
        u32 a = u32(addr - uartBase);
        static constexpr u8 ids[] = {0x11, 0x10, 0x14, 0, 0x0d, 0xf0, 5, 0xb1};
        if (a >= 0xfe0)
            return ids[(a - 0xfe0) / 4];
        if (a == 0) {
            if (input.empty())
                return 0;
            u8 c = input.front();
            input.pop_front();
            return c;
        }
        if (a == 0x18)
            return 0x85 | (input.empty() ? 0x10 : 0);
        if (a == 0x3c || a == 0x40)
            return (input.empty() ? 0x20 : 0x30) & (a == 0x40 ? uart[14] : ~0u);
        return a < 64 ? uart[a >> 2] : 0;
    }
    if (addr - cpuBase < 0x10000) {
        u32 a = u32(addr - cpuBase);
        if (a == 0)
            return ctl;
        if (a == 4)
            return pmr;
        if (a == 0xc || a == 0x18) {
            unsigned n = irq();
            if (a == 0xc && n < 64) {
                active |= 1ULL << n;
                pending &= ~(1ULL << n);
            }
            return n;
        }
        if (a == 0x14)
            return 0xff;
        if (a == 0xfc)
            return 0x0202043b;
        return 0;
    }
    if (addr - gicBase < 0x10000) {
        u32 a = u32(addr - gicBase);
        if (a == 0)
            return dist;
        if (a == 4)
            return 1;
        if (a == 8)
            return 0x0200043b;
        if (a == 0xfe8)
            return 0x20;
        if (a >= 0x80 && a < 0x88)
            return u32(group >> (8 * (a - 0x80)));
        if (a >= 0x100 && a < 0x400 && (a & 127) < 8) {
            u64 map = a < 0x200 ? enable : a < 0x300 ? pending : active;
            return u32(map >> (8 * (a & 7)));
        }
        if (a >= 0x400 && a < 0x440) {
            u32 result = 0;
            for (unsigned n = 0; n < size && n < 4 && a + n < 0x440; n++)
                result |= u32(priority[a - 0x400 + n]) << (8 * n);
            return result;
        }
        if (a >= 0x800 && a < 0x840)
            return 0x01010101;
        if (a >= 0xc00 && a < 0xc10)
            return gicCfg[(a - 0xc00) / 4];
        return 0;
    }
    return 0;
}

void Arm64::writeDevice(u64 addr, unsigned size, u32 value) {
    nextIrq = 0;
    if (addr - rtcBase < 0x1000) {
        switch (addr - rtcBase) {
            case 4:
                rtcMatch = value;
                scheduleAlarm(false);
                break;
            case 8:
                rtcLoad = value;
                rtcStart = m.ticks;
                scheduleAlarm(false);
                break;
            case 16:
                rtcEnabled = value & 1;
                break;
            case 28:
                if (value & 1)
                    scheduleAlarm(true);
                break;
        }
        return;
    }
    if (addr - 0xa002000 < 8192) {
        ((addr & 4096) ? m.blocks.tablet : keyboard).mmioWrite(u32(addr & 4095), size, value, m.ram);
        return;
    }
    if (addr - 0xa000000 < 8192) {
        if (size == 4)
            diskWrite((addr >> 12) & 1, u32(addr & 4095), value);
        return;
    }
    if (addr - uartBase < 0x1000) {
        u32 a = u32(addr - uartBase);
        if (!a && m.serial.size() < 1048576)
            m.serial.push_back(char(value));
        if (a < 64)
            uart[a >> 2] = value;
        return;
    }
    if (addr - cpuBase < 0x10000) {
        u32 a = u32(addr - cpuBase);
        if (!a)
            ctl = value;
        if (a == 4)
            pmr = value & 255;
        if ((a == 0x10 || a == 0x1000) && (value & 1023) < 64)
            active &= ~(1ULL << (value & 63));
        return;
    }
    if (addr - gicBase < 0x10000) {
        u32 a = u32(addr - gicBase);
        if (a == 0)
            dist = value;
        if (a >= 0x80 && a < 0x88) {
            unsigned shift = 8 * (a & 7);
            group = (group & ~(0xffffffffULL << shift)) | (u64(value) << shift);
        }
        if (a >= 0x100 && a < 0x400 && (a & 127) < 8) {
            u64& map = a < 0x200 ? enable : a < 0x300 ? pending : active;
            u64 bits = u64(value) << (8 * (a & 7));
            if (a & 128)
                map &= ~bits;
            else
                map |= bits;
        }
        if (a >= 0x400 && a < 0x440) {
            for (unsigned n = 0; n < size && n < 4 && a + n < 0x440; n++)
                priority[a - 0x400 + n] = u8(value >> (8 * n));
        }
        if (a >= 0xc00 && a < 0xc10)
            gicCfg[(a - 0xc00) / 4] = value;
        if (a == 0xf00 && (((value >> 24) & 3) == 2 || (value & (1 << 16))))
            pending |= 1ULL << (value & 15);
    }
}
} // namespace layer

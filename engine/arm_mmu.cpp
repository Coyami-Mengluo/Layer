#include "arm64.h"
#include "vm.h"
#include <cstring>

namespace layer {
// The low bit protects translated code. Each outstanding exclusive monitor
// adds two. The count is bounded by the eight virtual CPUs.
void Arm64::clearExclusive() {
    if (exclusive == ~0ULL) return;
    auto guard = lockDevice();
    // Another CPU may have revoked this while we upgraded the bus lock.
    if (exclusive == ~0ULL) return;
    lead().watched[(exclusive - base) >> 12] -= reservationWatch;
    exclusive = ~0ULL;
    exclusiveSize = 0;
}

void Arm64::reserveAddress(u64 physical, unsigned size) {
    clearExclusive();
    exclusive = physical;
    exclusiveSize = size;
    lead().watched[(physical - base) >> 12] += reservationWatch;
}

void Arm64::beforeDma() {
    auto& p = lead();
    // A queue may write through aliases of any translated block. Drop
    // incoming direct links before any worker can re-enter native code.
    ++p.codeStamp;
    for (unsigned i=0; i<p.coreCount(); ++i) {
        auto& c = p.cpuAt(i);
        if (c.exclusive == ~0ULL) continue;
        p.watched[(c.exclusive-base)>>12] -= reservationWatch;
        c.exclusive = ~0ULL;
        c.exclusiveSize = 0;
    }
}

u64 Arm64::readRam(u32 offset, unsigned size) const {
    const auto* p = m.ram.data() + offset;
    if (primary || smp) return LongCpu::sharedRead(p, int(size));
    return size == 8 ? le64(p) : size == 4 ? le32(p) : size == 2 ? le16(p) : *p;
}

void Arm64::writeRam(u32 offset, unsigned size, u64 value) {
    auto& p = lead();
    auto& watch = p.watched[offset >> 12];
    auto* ptr = m.ram.data() + offset;
    if (!watch) {
        if (primary || smp) LongCpu::sharedWrite(ptr, int(size), value);
        else std::memcpy(ptr, &value, size);
        return;
    }
    auto guard = lockDevice();
    if (watch & codeWatch) {
        watch &= ~codeWatch;
        ++p.codeStamp;
    }
    if (watch) {
        // Invalidate even an ABA write. Unrelated words on the same page
        // keep their reservations, so unrelated locks can make progress.
        const u64 start = base + offset;
        for (unsigned i=0; i<p.coreCount(); ++i) {
            auto& c = p.cpuAt(i);
            if (c.exclusive < start + size && start < c.exclusive + c.exclusiveSize) {
                watch -= reservationWatch;
                c.exclusive = ~0ULL;
                c.exclusiveSize = 0;
            }
        }
    }
    std::memcpy(ptr, &value, size);
}

void Arm64::invalidate() {
    invalidateJit();
    fastStamp += 2;
    if (fastStamp >= 4096) {
        for (auto& rows : fast)
            for (auto& e : rows)
                e = {};
        fastStamp = 2;
    }
    if (!++epoch) {
        for (auto& rows : cache)
            for (auto& e : rows)
                e.epoch = 0;
        epoch = 1;
    }
}

void Arm64::exception(u32 syndrome, u64 fault, u64 address, bool irq) {
    if (!irq) {
        esr = syndrome;
        far = fault;
    }
    spsr = ps;
    elr = address;
    u32 offset = (ps & A32) ? 0x600 : !el1() ? 0x400 : (ps & 1) ? 0x200 : 0;
    pc = vbar + offset + (irq ? 0x80 : 0);
    ps = (ps & NZCV) | 0x3c5;
    clearExclusive();
    if (!vbar)
        unsupported("exception without vector");
}

bool Arm64::abort(u64 address, Access access, unsigned code) {
    u32 ec = (access == Execute ? 0x20 : 0x24) + el1();
    exception((ec << 26) | (1 << 25) | (access == Write ? 64 : 0) | code, address, here);
    return false;
}

Arm64::Mapping Arm64::walk(u64 va, Access access, bool user) {
    if (!(sctlr & 1))
        return {va};
    unsigned high = (va >> 55) & 1;
    u64 addr = va;
    if (tcr & (1ULL << (37 + high)))
        addr = high ? addr | 0xff00000000000000ULL : addr & 0x00ffffffffffffffULL;
    unsigned tsz = (tcr >> (16 * high)) & 63;
    if (tsz < 16 || tsz > 39 || ((high ? ~addr : addr) >> (64 - tsz)) ||
        (tcr & (1ULL << (7 + 16 * high))))
        return {0, 4};
    unsigned level = 3 - (63 - tsz - 12) / 9;
    u64 table = ttbr[high] & 0x0000fffffffffffeULL;
    unsigned first = 64 - tsz - (39 - 9 * level);
    table &= ~mask(first + 3);
    u64 flags = 0;
    for (; level <= 3; level++) {
        unsigned shift = 39 - 9 * level;
        u64 word = table + 8 * ((addr >> shift) & mask(first));
        first = 9;
        if (word < base || word - base > m.ram.size() - 8)
            return {0, 4 + level};
        u64 ent = readRam(u32(word - base), 8);
        if (!(ent & 1))
            return {0, 4 + level};
        table = ent & 0x0000fffffffff000ULL;
        if (level < 3 && (ent & 2)) {
            flags |= ent;
            continue;
        }
        if (!level || (level == 3 && !(ent & 2)))
            return {0, 4 + level};
        if (!(ent & (1 << 10)))
            return {0, 8 + level};
        bool accessible = (ent & (1 << 6)) && !(flags & (1ULL << 61));
        bool ro = (ent & (1 << 7)) || (flags & (1ULL << 62));
        bool xn = user ? (ent & (1ULL << 54)) || (flags & (1ULL << 60))
                       : (ent & (1ULL << 53)) || (flags & (1ULL << 59));
        if ((user && !accessible) || (access == Write && ro) || (access == Execute && xn))
            return {0, 12 + level};
        return {(table & ~mask(shift)) | (addr & mask(shift))};
    }
    return {0, 7};
}

Arm64::Mapping Arm64::probe(u64 va, Access access, bool asUser) {
    bool user = asUser || !el1();
    u64 key = pageKey(va, user);
    auto& entry = slot(va, access);
    if (entry.epoch == epoch && entry.key == key)
        return {u64(entry.address) | (va & 4095)};
    auto a = walk(va, access, user);
    if (!a.fault && a.address <= UINT32_MAX) {
        u32 pa = u32(a.address & pageMask);
        if (access == Execute && entry.epoch == epoch)
            invalidateJit(); // the old fast jump no longer proves execute permission
        entry = {key, pa, epoch};
        if (access != Execute && pa >= base && pa - base <= m.ram.size() - 4096) {
            unsigned idx = unsigned(((va >> 12) ^ (va >> 23)) & (slots - 1));
            fast[access][idx] = {(va & pageMask) | fastStamp | u64(user), m.ram.data() + (pa - base)};
        }
    }
    return a;
}

bool Arm64::translate(u64 va, Access access, u64& address, bool asUser) {
    const auto mapping = probe(va, access, asUser);
    if (mapping.fault)
        return abort(va, access, mapping.fault);
    address = mapping.address;
    return true;
}

bool Arm64::codePage(u64 address, u32& page) {
    if (address & 3)
        return abort(address, Execute, 0x21);
    u64 addr;
    if (!translate(address, Execute, addr))
        return false;
    auto offset = (addr & pageMask) - base;
    if (offset > m.ram.size() - 4096)
        return abort(address, Execute, 0x10);
    page = u32(offset);
    return true;
}

bool Arm64::load(u64 a, unsigned size, u64& result, bool asUser) {
    u64 addr;
    if (!translate(a, Read, addr, asUser))
        return false;
    result = 0;
    if ((a & 4095) > 4096 - size) {
        u64 part;
        for (unsigned k = 0; k < size; k++) {
            if (!load(a + k, 1, part, asUser))
                return false;
            result |= part << (8 * k);
        }
    } else if (addr - base <= m.ram.size() - size)
        result = readRam(u32(addr - base), size);
    else if (addr - framebuffer < m.display.length()) {
        auto guard = lockDevice();
        result = m.display.read(Display::base + u32(addr - framebuffer), size);
    } else
        result = readDevice(addr, size) & mask(8 * size);
    return true;
}

bool Arm64::store(u64 a, unsigned size, u64 value, bool asUser) {
    u64 addr;
    if (!translate(a, Write, addr, asUser))
        return false;
    if ((a & 4095) > 4096 - size) {
        u64 second;
        if (!translate(a + size - 1, Write, second, asUser))
            return false;
        for (unsigned k = 0; k < size; k++)
            if (!store(a + k, 1, value >> (8 * k), asUser))
                return false;
    } else if (addr - base <= m.ram.size() - size)
        writeRam(u32(addr - base), size, value);
    else if (addr - framebuffer < m.display.length()) {
        auto guard = lockDevice();
        m.display.write(Display::base + u32(addr - framebuffer), size, value);
    } else
        writeDevice(addr, size, u32(value));
    return true;
}
} // namespace layer

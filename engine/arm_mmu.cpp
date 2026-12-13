#include "arm64.h"
#include "vm.h"
#include <cstring>

namespace layer {
void Arm64::invalidate() {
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
    pc = vbar + (!el1() ? 0x400 : (ps & 1) ? 0x200 : 0) + (irq ? 0x80 : 0);
    ps = (ps & NZCV) | 0x3c5;
    exclusive = ~0ULL;
    if (!vbar)
        unsupported("exception without vector");
}

void Arm64::abort(u64 address, Access access, unsigned code) {
    u32 ec = (access == Execute ? 0x20 : 0x24) + el1();
    exception((ec << 26) | (1 << 25) | (access == Write ? 64 : 0) | code, address, here);
    throw Trap{};
}

u64 Arm64::walk(u64 va, Access access, bool user) {
    if (!(sctlr & 1))
        return va;
    unsigned high = (va >> 55) & 1;
    u64 addr = va;
    if (tcr & (1ULL << (37 + high)))
        addr = high ? addr | 0xff00000000000000ULL : addr & 0x00ffffffffffffffULL;
    unsigned tsz = (tcr >> (16 * high)) & 63;
    if (tsz < 16 || tsz > 39 || ((high ? ~addr : addr) >> (64 - tsz)) ||
        (tcr & (1ULL << (7 + 16 * high))))
        abort(va, access, 4);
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
            abort(va, access, 4 + level);
        u64 ent = le64(m.ram.data() + (word - base));
        if (!(ent & 1))
            abort(va, access, 4 + level);
        table = ent & 0x0000fffffffff000ULL;
        if (level < 3 && (ent & 2)) {
            flags |= ent;
            continue;
        }
        if (!level || (level == 3 && !(ent & 2)))
            abort(va, access, 4 + level);
        if (!(ent & (1 << 10)))
            abort(va, access, 8 + level);
        bool accessible = (ent & (1 << 6)) && !(flags & (1ULL << 61));
        bool ro = (ent & (1 << 7)) || (flags & (1ULL << 62));
        bool xn = user ? (ent & (1ULL << 54)) || (flags & (1ULL << 60))
                       : (ent & (1ULL << 53)) || (flags & (1ULL << 59));
        if ((user && !accessible) || (access == Write && ro) || (access == Execute && xn))
            abort(va, access, 12 + level);
        return (table & ~mask(shift)) | (addr & mask(shift));
    }
    abort(va, access, 7);
}

u64 Arm64::translate(u64 va, Access access, bool asUser) {
    bool user = asUser || !el1();
    u64 key = (va & pageMask) | u64(user);
    auto& entry = cache[access][((va >> 12) ^ (va >> 23)) & (slots - 1)];
    if (entry.epoch == epoch && entry.key == key)
        return u64(entry.address) | (va & 4095);
    auto a = walk(va, access, user);
    if (a <= UINT32_MAX)
        entry = {key, u32(a & pageMask), epoch};
    return a;
}

u32 Arm64::codePage(u64 address) {
    if (address & 3)
        abort(address, Execute, 0x21);
    u64 page = (translate(address, Execute) & pageMask) - base;
    if (page > m.ram.size() - 4096)
        abort(address, Execute, 0x10);
    return u32(page);
}

u64 Arm64::load(u64 a, unsigned size, bool asUser) {
    auto addr = translate(a, Read, asUser);
    u64 result = 0;
    if ((a & 4095) > 4096 - size) {
        for (unsigned k = 0; k < size; k++)
            result |= load(a + k, 1, asUser) << (8 * k);
    } else if (addr - base <= m.ram.size() - size)
        std::memcpy(&result, m.ram.data() + (addr - base), size);
    else if (addr - framebuffer < m.display.length())
        return m.display.read(Display::base + u32(addr - framebuffer), size);
    else
        result = readDevice(addr, size) & mask(8 * size);
    return result;
}

void Arm64::store(u64 a, unsigned size, u64 value, bool asUser) {
    auto addr = translate(a, Write, asUser);
    if ((a & 4095) > 4096 - size) {
        translate(a + size - 1, Write, asUser);
        for (unsigned k = 0; k < size; k++)
            store(a + k, 1, value >> (8 * k), asUser);
    } else if (addr - base <= m.ram.size() - size)
        std::memcpy(m.ram.data() + (addr - base), &value, size);
    else if (addr - framebuffer < m.display.length())
        m.display.write(Display::base + u32(addr - framebuffer), size, value);
    else
        writeDevice(addr, size, u32(value));
}
} // namespace layer

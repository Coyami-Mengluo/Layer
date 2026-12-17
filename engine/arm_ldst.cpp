#include "arm64.h"
#include "vm.h"

namespace layer {
void Arm64::memory(u32 i) {
    unsigned t = i & 31, n = (i >> 5) & 31, b = (i >> 10) & 31, r = (i >> 16) & 31;
    bool simd = i & (1 << 26), read = i & (1 << 22);
    unsigned scale = i >> 30, opc = (i >> 22) & 3;
    u64 address = regsp(n);
    bool user = false;
    // A fault in the second page must leave the base register usable on
    // retry, including LDP Xn, Xt, [Xn]. Do not read MMIO during preflight.
    auto checkPages = [&](u64 a, unsigned bytes) {
        if ((a & 4095) > 4096 - bytes) {
            const Access access = read ? Read : Write;
            u64 ignored;
            return translate(a, access, ignored, user) &&
                   translate((a & pageMask) + 4096, access, ignored, user);
        }
        return true;
    };
    auto part = [&](u64 a, unsigned index, unsigned size, bool signedLoad = false, bool wide = true) {
        // Do not pay the cost of passing an out-parameter through the slow
        // MMU path on every successful scalar access. Only a matching TLB
        // entry with these exact permissions can name a full RAM page.
        auto& entry = slot(a, read ? Read : Write);
        unsigned offset = a & 4095;
        if (!simd && offset <= 4096 - size && entry.epoch == epoch &&
            entry.key == pageKey(a, user || !el1()) && entry.address >= base &&
            entry.address - base <= m.ram.size() - 4096) {
            const u32 pos = u32(entry.address - base) + offset;
            if (read) {
                u64 v = readRam(pos, size);
                set(index, signedLoad ? u64(sign(v, 8 * size)) : v, wide);
            } else writeRam(pos, size, get(index));
            return true;
        }
        if (simd) {
            auto& v = vec[index];
            if (read) {
                u64 lo, hi = 0;
                if (!load(a, size == 16 ? 8 : size, lo, user) ||
                    (size == 16 && !load(a + 8, 8, hi, user)))
                    return false;
                v = {lo, hi};
            } else {
                if (!store(a, size == 16 ? 8 : size, v.lo, user) ||
                    (size == 16 && !store(a + 8, 8, v.hi, user)))
                    return false;
            }
        } else if (read) {
            u64 value;
            if (!load(a, size, value, user))
                return false;
            set(index, signedLoad ? u64(sign(value, 8 * size)) : value, wide);
        } else if (!store(a, size, get(index), user))
            return false;
        return true;
    };
    if ((i & 0x3b000000) == 0x18000000) {
        address = here + sign(i >> 5, 19) * 4;
        read = true;
        if (scale == 3)
            return;
        part(address, t, simd ? 4 << scale : scale == 1 ? 8 : 4, scale == 2);
        return;
    }
    if ((i & 0x3a000000) == 0x28000000) {
        if (scale == 3)
            unsupported("load/store pair size");
        unsigned size = simd ? 4 << scale : scale == 2 ? 8 : 4;
        unsigned mode = (i >> 23) & 3;
        u64 update = address + sign(i >> 15, 7) * size;
        if (mode != 1)
            address = update;
        if (!checkPages(address, 2 * size) || !part(address, t, size, scale == 1) ||
            !part(address + size, b, size, scale == 1))
            return;
        if (mode & 1)
            setsp(n, update);
        return;
    }
    if ((i & 0x3f000000) == 0x08000000) {
        unsigned size = 1 << scale;
        bool pair = i & (1 << 21), ordered = i & (1 << 23);
        if (ordered && pair)
            unsupported("atomic compare");
        unsigned bytes = (pair ? 2 : 1) * size;
        if (address & (bytes - 1)) {
            (void)abort(address, read ? Read : Write, 0x21);
            return;
        }
        if (ordered) {
            if (!read) std::atomic_thread_fence(std::memory_order_release);
            if (!part(address, t, size)) return;
            if (read) std::atomic_thread_fence(std::memory_order_acquire);
            return;
        }
        u64 physical = 0;
        if (!translate(address, read ? Read : Write, physical)) return;
        if (physical < base || physical - base > m.ram.size() - bytes) {
            (void)abort(address, read ? Read : Write, 0x10);
            return;
        }
        // Match a reservation on the physical bytes, including writes
        // through aliases which restored the original value (ABA). Keep
        // the check, any paired access and code invalidation indivisible.
        auto guard = lockDevice();
        if (!read) {
            bool success = exclusive == physical && exclusiveSize == bytes;
            clearExclusive();
            if (!success) {
                set(r, 1);
                return;
            }
        }
        if (!part(address, t, size) || (pair && !part(address + size, b, size)))
            return;
        if (read)
            reserveAddress(physical, bytes);
        else
            set(r, 0);
        return;
    }
    if ((i & 0x3a000000) == 0x38000000) {
        if (simd && (opc & 2))
            scale = 4;
        if (!simd && opc >= 2 && scale == 3)
            return; // prefetch
        if (!simd)
            read = opc != 0;
        unsigned size = 1 << scale;
        u64 update = 0;
        bool writeback = false;
        if (i & (1 << 24))
            address += u64((i >> 10) & 4095) * size;
        else if (i & (1 << 21)) {
            if (((i >> 10) & 3) != 2)
                unsupported("atomic memory");
            unsigned ext = (i >> 13) & 7;
            u64 off = get(r);
            if (!(ext & 1))
                off = ext & 4 ? u64(i32(off)) : u32(off);
            address += off << ((i & (1 << 12)) ? scale : 0);
        } else {
            auto mode = (i >> 10) & 3;
            update = address + sign(i >> 12, 9);
            if (mode != 1)
                address = update;
            writeback = mode & 1;
            user = mode == 2;
        }
        if ((size == 16 && !checkPages(address, size)) ||
            !part(address, t, size, opc >= 2, opc == 2 || size == 8))
            return;
        if (writeback)
            setsp(n, update);
        return;
    }
    // Advanced SIMD loads/stores of a single member or interleaved structures.
    // Stage register changes until all reads in the instruction succeed.
    if ((i & 0x3e000000) == 0x0c000000) {
        bool single = i & (1 << 24), q = i & (1 << 30), replicate = false;
        unsigned width = q ? 16 : 8, log = (i >> 10) & 3, index = 0, regs = 0;
        if (single) {
            regs = 1 + ((i >> 21) & 1) + ((i >> 12) & 2);
            unsigned mode = (i >> 14) & 3;
            replicate = mode == 3;
            if (replicate) {
                if (!read)
                    unsupported("SIMD replicate store");
            } else {
                if (mode == 2 && (log & 1))
                    ++mode;
                log = mode;
                index = ((q ? 8 : 0) | ((i >> 10) & 7)) >> log;
            }
        } else {
            unsigned k = (i >> 12) & 15;
            unsigned count = k == 7 ? 1 : k == 10 ? 2 : k == 6 ? 3 : k == 2 ? 4 : 0;
            if (count) {
                if (!checkPages(address, width * count))
                    return;
                for (unsigned j = 0; j < count; j++)
                    if (!part(address + width * j, (t + j) & 31, width))
                        return;
                if (i & (1 << 23))
                    setsp(n, address + (r == 31 ? width * count : get(r)));
                return;
            }
            regs = k == 8 ? 2 : k == 4 ? 3 : k == 0 ? 4 : 0;
            if (!regs)
                unsupported("SIMD multiple load");
        }
        unsigned size = 1u << log, lanes = width / size;
        if (!checkPages(address, regs * (single ? size : width)))
            return;
        Vec values[4]{};
        for (unsigned k = 0; k < regs; k++)
            if ((single && !replicate) || !read)
                values[k] = vec[(t + k) & 31];
        u64 pointer = address;
        for (unsigned j = 0; j < (single ? 1 : lanes); j++)
            for (unsigned k = 0; k < regs; k++) {
                auto* location = reinterpret_cast<u8*>(&values[k]) + (index + j) * size;
                if (read) {
                    u64 value;
                    if (!load(pointer, size, value))
                        return;
                    for (unsigned l = 0; l < (replicate ? lanes : 1); l++)
                        std::memcpy(location + l * size, &value, size);
                } else {
                    u64 value = 0;
                    std::memcpy(&value, location, size);
                    if (!store(pointer, size, value))
                        return;
                }
                pointer += size;
            }
        if (read)
            for (unsigned k = 0; k < regs; k++)
                vec[(t + k) & 31] = values[k];
        if (i & (1 << 23))
            setsp(n, r == 31 ? pointer : address + get(r));
        return;
    }
    unsupported("load/store");
}
} // namespace layer

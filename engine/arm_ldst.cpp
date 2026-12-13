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
            translate(a, access, user);
            translate((a & pageMask) + 4096, access, user);
        }
    };
    auto part = [&](u64 a, unsigned index, unsigned size, bool signedLoad = false, bool wide = true) {
        if (simd) {
            auto& v = vec[index];
            if (read) {
                u64 lo = load(a, size == 16 ? 8 : size, user);
                u64 hi = size == 16 ? load(a + 8, 8, user) : 0;
                v = {lo, hi};
            } else {
                store(a, size == 16 ? 8 : size, v.lo, user);
                if (size == 16)
                    store(a + 8, 8, v.hi, user);
            }
        } else if (read) {
            u64 value = load(a, size, user);
            set(index, signedLoad ? u64(sign(value, 8 * size)) : value, wide);
        } else
            store(a, size, get(index), user);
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
        checkPages(address, 2 * size);
        part(address, t, size, scale == 1);
        part(address + size, b, size, scale == 1);
        if (mode & 1)
            setsp(n, update);
        return;
    }
    if ((i & 0x3f000000) == 0x08000000) {
        unsigned size = 1 << scale;
        bool pair = i & (1 << 21), ordered = i & (1 << 23);
        if (ordered && pair)
            unsupported("atomic compare");
        if (!ordered && !read) {
            bool success = exclusive == address && exclusiveSize == (pair ? 2 : 1) * size;
            exclusive = ~0ULL;
            if (!success) {
                set(r, 1);
                return;
            }
        }
        if (pair)
            checkPages(address, 2 * size);
        part(address, t, size);
        if (pair)
            part(address + size, b, size);
        if (!ordered) {
            if (read) {
                exclusive = address;
                exclusiveSize = (pair ? 2 : 1) * size;
            } else
                set(r, 0);
        }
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
        if (size == 16)
            checkPages(address, size);
        part(address, t, size, opc >= 2, opc == 2 || size == 8);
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
                checkPages(address, width * count);
                for (unsigned j = 0; j < count; j++)
                    part(address + width * j, (t + j) & 31, width);
                if (i & (1 << 23))
                    setsp(n, address + (r == 31 ? width * count : get(r)));
                return;
            }
            regs = k == 8 ? 2 : k == 4 ? 3 : k == 0 ? 4 : 0;
            if (!regs)
                unsupported("SIMD multiple load");
        }
        unsigned size = 1u << log, lanes = width / size;
        checkPages(address, regs * (single ? size : width));
        Vec values[4]{};
        for (unsigned k = 0; k < regs; k++)
            if ((single && !replicate) || !read)
                values[k] = vec[(t + k) & 31];
        u64 pointer = address;
        for (unsigned j = 0; j < (single ? 1 : lanes); j++)
            for (unsigned k = 0; k < regs; k++) {
                auto* location = reinterpret_cast<u8*>(&values[k]) + (index + j) * size;
                if (read) {
                    u64 value = load(pointer, size);
                    for (unsigned l = 0; l < (replicate ? lanes : 1); l++)
                        std::memcpy(location + l * size, &value, size);
                } else {
                    u64 value = 0;
                    std::memcpy(&value, location, size);
                    store(pointer, size, value);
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

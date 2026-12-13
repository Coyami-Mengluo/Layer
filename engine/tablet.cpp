#include "tablet.h"
#include <algorithm>
#include <cstring>

namespace layer {
namespace {
constexpr u8 ready = 4, featuresOk = 8, needsReset = 64, failed = 128;
constexpr u16 evSyn = 0, evKey = 1, evAbs = 3, touch = 0x14a;
constexpr u32 maxCoord = 2047;

bool range(std::span<const u8> mem, u64 at, u64 n) {
    return at <= mem.size() && n <= mem.size() - at;
}

void capability(u8* c, u8 next, u8 type, u32 offset, u32 bytes) {
    c[0] = 9; // vendor specific
    c[1] = next;
    c[2] = type == 2 ? 20 : 16;
    c[3] = type;
    put32(c + 8, offset);
    put32(c + 12, bytes);
}
} // namespace

u32 Tablet::pciRead(u8 reg) const {
    if (!present || reg > 252)
        return ~0u;
    u8 cfg[256]{};
    put32(cfg, 0x10521af4);
    put16(cfg + 4, command);
    put16(cfg + 6, 0x10 | (isr ? 8 : 0));
    put32(cfg + 8, 0x09800001);
    put32(cfg + 0x10, bar);
    put32(cfg + 0x2c, 0x00121af4);
    cfg[0x34] = 0x40;
    cfg[0x3c] = line;
    cfg[0x3d] = 1;
    capability(cfg + 0x40, 0x50, 1, 0, 56);
    capability(cfg + 0x50, 0x64, 2, notify, 4);
    put32(cfg + 0x60, 2);
    capability(cfg + 0x64, 0x74, 3, interrupt, 1);
    capability(cfg + 0x74, 0, 4, config, 136);
    return le32(cfg + reg);
}

void Tablet::pciWrite(u8 reg, u32 mask, u32 value) {
    auto replace = [&](u32 old) { return (old & ~mask) | (value & mask); };
    if (reg == 4)
        command = u16(replace(command) & 0x406);
    if (reg == 0x10)
        bar = replace(bar) & ~0xfffu;
    if (reg == 0x3c) {
        u8 n = replace(line);
        if (n >= 9 && n <= 11)
            line = n;
    }
}

void Tablet::reset() {
    for (auto& q : queues)
        q = Queue{};
    current = 0;
    status = isr = select = subselect = 0;
    deviceBank = driverBank = accepted[0] = accepted[1] = 0;
    pending.clear();
    pressed = false;
}

bool Tablet::active() const {
    return present && (command & 6) == 6 &&
           (status & (ready | featuresOk | needsReset | failed)) == (ready | featuresOk) &&
           queues[0].enabled;
}

void Tablet::configData(u8* out) const {
    out[0] = select;
    out[1] = subselect;
    u8& size = out[2];
    u8* payload = out + 8;
    auto name = [&](const char* v) {
        size = u8(std::strlen(v));
        std::memcpy(payload, v, size);
    };
    if (select == 0x11) {
        if (subselect == evKey) {
            size = touch / 8 + 1;
            payload[touch / 8] = 1u << (touch % 8);
        } else if (subselect == evAbs) {
            size = 1;
            payload[0] = 3; // ABS_X, ABS_Y
        }
    } else if (select == 0x12 && subselect <= 1) {
        size = 20;
        put32(payload + 4, maxCoord);
    } else if (subselect == 0) {
        switch (select) {
            case 1:
                name("Layer Touchscreen");
                break;
            case 2:
                name("Layer-1");
                break;
            case 3:
                size = 8;
                put16(payload, 6);
                put16(payload + 2, 0x1af4);
                put16(payload + 4, 0x1052);
                put16(payload + 6, 1);
                break;
            case 0x10:
                size = 1;
                payload[0] = 2; // INPUT_PROP_DIRECT
                break;
        }
    }
}

u64 Tablet::read(u32 offset, int width) const {
    if (width < 1 || width > 8)
        return ~0ULL;
    if (offset == interrupt) {
        u8 result = isr;
        isr = 0;
        return result;
    }
    u8 data[136]{};
    if (offset >= config && offset - config <= sizeof(data) - width) {
        offset -= config;
        configData(data);
    } else if (offset < 56) {
        put32(data, deviceBank);
        put32(data + 4, deviceBank == 1 ? 1 : 0); // VIRTIO_F_VERSION_1
        put32(data + 8, driverBank);
        if (driverBank < 2)
            put32(data + 12, accepted[driverBank]);
        put16(data + 16, 0xffff);
        put16(data + 18, 2);
        data[20] = status;
        put16(data + 22, current);
        if (current < 2) {
            auto& q = queues[current];
            put16(data + 24, q.size);
            put16(data + 26, 0xffff);
            put16(data + 28, q.enabled);
            put16(data + 30, current);
            put64(data + 32, q.desc);
            put64(data + 40, q.avail);
            put64(data + 48, q.used);
        }
    } else
        return 0;
    u64 value = 0;
    std::memcpy(&value, data + offset, width);
    return value;
}

void Tablet::write(u32 offset, int width, u64 value, std::span<u8> memory) {
    if (offset >= config && offset <= config + 1) {
        if (offset == config) {
            select = u8(value);
            if (width >= 2)
                subselect = u8(value >> 8);
        } else
            subselect = u8(value);
        return;
    }
    if (offset == notify || offset == notify + 2) {
        if (active()) {
            if (u16(value) == 0)
                deliver(memory);
            if (u16(value) == 1)
                respond(memory);
        }
        return;
    }
    if (width == 4 && offset == 0)
        deviceBank = u32(value);
    else if (width == 4 && offset == 8)
        driverBank = u32(value);
    else if (width == 4 && offset == 12 && driverBank < 2 && !(status & featuresOk))
        accepted[driverBank] = u32(value);
    else if (width == 1 && offset == 20) {
        if (!u8(value)) {
            reset();
            return;
        }
        status = u8(value) | (status & needsReset);
        if ((status & featuresOk) && (accepted[0] != 0 || accepted[1] != 1))
            status &= ~featuresOk;
    } else if (width == 2 && offset == 22)
        current = u16(value);
    else if (current < 2) {
        auto& q = queues[current];
        if (q.enabled)
            return;
        if (width == 2 && offset == 24 && value && value <= capacity && !(value & (value - 1)))
            q.size = u16(value);
        if (width == 2 && offset == 28 && value == 1) {
            // One complete contact needs four events. Do not advertise a
            // functioning device if its queue can never take a report.
            if (!current && q.size < 4)
                invalid();
            else
                q.enabled = true;
        }
        if (offset >= 32 && offset < 56) {
            u64& addr = offset < 40 ? q.desc : offset < 48 ? q.avail : q.used;
            if (width == 8 && !(offset & 7))
                addr = value;
            if (width == 4 && !(offset & 3)) {
                const unsigned shift = (offset & 4) * 8;
                addr = (addr & ~(0xffffffffULL << shift)) | (u64(u32(value)) << shift);
            }
        }
    }
}

void Tablet::invalid() {
    status |= needsReset;
    isr |= 2;
}

bool Tablet::check(Queue& q, std::span<u8> mem, unsigned& count) {
    if (!q.enabled)
        return false;
    if (!q.size || q.size > capacity || (q.size & (q.size - 1)) || (q.desc & 15) || (q.avail & 1) ||
        (q.used & 3) || !range(mem, q.desc, 16 * q.size) || !range(mem, q.avail, 4 + 2 * q.size) ||
        !range(mem, q.used, 4 + 8 * q.size)) {
        invalid();
        return false;
    }
    count = u16(le16(mem.data() + q.avail + 2) - q.last);
    if (count > q.size) {
        invalid();
        return false;
    }
    return true;
}

void Tablet::complete(Queue& q, std::span<u8> mem, u16 head, u32 length) {
    u8* ring = mem.data() + q.used;
    u8* entry = ring + 4 + 8 * (q.end % q.size);
    put32(entry, head);
    put32(entry + 4, length);
    ++q.last;
    ++q.end;
    put16(ring + 2, q.end);
    if (!(le16(mem.data() + q.avail) & 1))
        isr |= 1;
}

void Tablet::respond(std::span<u8> mem) {
    // This device has no feedback features. Return posted status buffers.
    auto& q = queues[1];
    unsigned count;
    if (!check(q, mem, count))
        return;
    for (unsigned i = 0; i < count; ++i) {
        u16 id = le16(mem.data() + q.avail + 4 + 2 * (q.last % q.size));
        if (id >= q.size) {
            invalid();
            return;
        }
        complete(q, mem, id, 0);
    }
}

void Tablet::deliver(std::span<u8> mem) {
    auto& q = queues[0];
    unsigned count;
    if (pending.empty() || !check(q, mem, count))
        return;
    while (!pending.empty() && count >= 4) {
        // Validate a complete contact before publishing even one event.
        u16 ids[4];
        u64 addr[4];
        for (unsigned i = 0; i < 4; ++i) {
            ids[i] = le16(mem.data() + q.avail + 4 + 2 * ((q.last + i) % q.size));
            if (ids[i] >= q.size) {
                invalid();
                return;
            }
            const u8* d = mem.data() + q.desc + 16 * ids[i];
            addr[i] = le64(d);
            if (le16(d + 12) != 2 || le32(d + 8) < 8 || !range(mem, addr[i], 8)) {
                invalid();
                return;
            }
        }
        const Point point = pending.front();
        pending.pop_front();
        auto event = [&](int i, u16 type, u16 code, u32 value) {
            u8* p = mem.data() + addr[i];
            put16(p, type);
            put16(p + 2, code);
            put32(p + 4, value);
            complete(q, mem, ids[i], 8);
        };
        event(0, evKey, touch, point.down);
        event(1, evAbs, 0, point.x);
        event(2, evAbs, 1, point.y);
        event(3, evSyn, 0, 0);
        count -= 4;
    }
}

void Tablet::contact(int x, int y, bool down, std::span<u8> memory) {
    if (!active() || (!down && !pressed))
        return;
    Point p{u16(std::clamp(x, 0, int(maxCoord))), u16(std::clamp(y, 0, int(maxCoord))), down};
    if (down && pressed && !pending.empty() && pending.back().down)
        pending.back() = p;
    else if (pending.size() + (down ? 1 : 0) < backlog)
        pending.push_back(p);
    else
        return;
    pressed = down;
    deliver(memory);
}
} // namespace layer

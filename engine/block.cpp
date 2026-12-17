#include "block.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace layer {
namespace {
constexpr unsigned QueueSize = 128, Page = 4096, IoBytes = 64;
constexpr u32 HEADER = 16, STATUS = 1, MAX_IO = 1024 * 1024;
constexpr u16 NEXT = 1, WRITE = 2;
constexpr u32 SIZE_LIMIT = 1 << 1, SEG_MAX = 1 << 2, READ_ONLY = 1 << 5, FLUSH = 1 << 9;
// A single virtio segment can span many guest pages. Advertise a total
// that fits the request decoder even when Linux coalesces adjacent pages.
constexpr u32 SegmentBytes = 64 * 1024, Segments = MAX_IO / SegmentBytes;
static_assert(Segments + 2 <= QueueSize && SegmentBytes * Segments == MAX_IO);

constexpr u32 mask(int n) {
    return n == 4 ? 0xffffffffu : (1u << (8 * n)) - 1;
}

bool within(std::span<const u8> memory, u64 addr, u32 n) {
    return addr <= memory.size() && n <= memory.size() - addr;
}
} // namespace

void BlockBus::attach(Disk* source, Disk* target, bool writableSource) {
    address = 0;
    for (int i = 0; i < 2; i++) {
        Device& dev = devices[i];
        dev = Device{};
        dev.disk = i == 0 ? source : target;
        dev.ro = i == 0 && !writableSource;
        dev.bar = (0xc000 + i * IoBytes) | 1;
        dev.irq = u8(11 - i);
    }
}

void BlockBus::attach(const std::array<std::unique_ptr<Disk>,6>& volumes) {
    constexpr const char* names[]={"updater","system","vendor","sys_prod","chip_prod","userdata"};
    constexpr u8 lines[]={11,10,5,6,7,15};
    address=0;
    for(unsigned i=0;i<volumes.size();++i) {
        Device& dev=devices[i];
        dev=Device{};
        dev.disk=volumes[i].get();
        dev.ro=!dev.disk || !dev.disk->writable();
        dev.serial=names[i];
        dev.bar=(0xc000+i*IoBytes)|1;
        dev.irq=lines[i];
    }
}

BlockBus::Device* BlockBus::selected() {
    if ((address & 0x80ff0700) != 0x80000000)
        return nullptr;
    u32 slot = (address >> 11) & 31;
    // PCI slot 3 has always belonged to the touch controller.
    if (slot==3) return nullptr;
    if (slot>3)--slot;
    if (slot < 1 || slot > 6 || !devices[slot - 1].disk)
        return nullptr;
    return devices + slot - 1;
}

u32 BlockBus::Device::config(u8 reg) const {
    switch (reg) {
        case 0:
            return 0x10011af4; // transitional block device
        case 4:
            return command | (isr ? 1u << 19 : 0);
        case 8:
            return 0x01000000;
        case 0x10:
            return bar;
        case 0x2c:
            return 0x00021af4;
        case 0x3c:
            return 0x100 | irq;
        default:
            return 0;
    }
}

void BlockBus::Device::configure(u8 reg, u32 bits, u32 value) {
    auto merge = [&](u32 old) { return (old & ~bits) | (bits & value); };
    switch (reg) {
        case 4:
            command = u16(merge(command) & 0x405);
            break;
        case 0x10:
            bar = (merge(bar) & ~(IoBytes - 1)) | 1;
            break;
        case 0x3c: {
            u8 line = merge(irq);
            if (line >= 9 && line <= 11)
                irq = line;
            break;
        }
    }
}

bool BlockBus::input(u16 port, int n, u32& data) {
    if (port == 0xcf8 && n == 4) {
        data = address;
        return true;
    }
    if (port >= 0xcfc && port < 0xd00) {
        const u8 reg = address & 0xfc;
        u32 v = ~0u;
        if ((address & 0x80ffff00) == 0x80000000) {
            v = reg == 0 ? 0x12378086 : reg == 8 ? 0x06000000 : reg == 4 ? 6 : 0;
        } else if ((address & 0x80ffff00) == 0x80001800 && tablet.available())
            v = tablet.pciRead(reg);
        else if ((address & 0x80ffff00) == 0x80004000 && gpu.present())
            v = gpu.pciRead(reg);
        else if (auto* dev = selected())
            v = dev->config(reg);
        data = (v >> ((port & 3) * 8)) & mask(n);
        return true;
    }
    for (auto& dev : devices) {
        if (dev.disk && (dev.command & 1) && u32(port & ~(IoBytes - 1)) == (dev.bar & ~1u)) {
            data = dev.read(port & (IoBytes - 1), n) & mask(n);
            return true;
        }
    }
    return false;
}

bool BlockBus::output(u16 port, int n, u32 data, int& irq, std::span<u8> ram) {
    irq = -1;
    if (port == 0xcf8 && n == 4) {
        address = data & ~3u;
        return true;
    }
    if (port >= 0xcfc && port < 0xd00) {
        int shift = (port & 3) * 8;
        if ((address & 0x80ffff00) == 0x80001800 && tablet.available())
            tablet.pciWrite(address & 0xfc, mask(n) << shift, data << shift);
        else if ((address & 0x80ffff00) == 0x80004000 && gpu.present())
            gpu.pciWrite(address & 0xfc,mask(n)<<shift,data<<shift);
        else if (auto* d = selected())
            d->configure(address & 0xfc, mask(n) << shift, data << shift);
        return true;
    }
    for (auto& dev : devices) {
        if (dev.disk && (dev.command & 1) && u32(port & ~(IoBytes - 1)) == (dev.bar & ~1u)) {
            dev.write(port & (IoBytes - 1), n, data & mask(n), ram);
            if (dev.isr && !(dev.command & 0x400))
                irq = dev.irq;
            return true;
        }
    }
    return false;
}

u32 BlockBus::Device::offered() const {
    return SIZE_LIMIT | SEG_MAX | FLUSH | (ro ? READ_ONLY : 0);
}

u32 BlockBus::Device::read(u8 reg, int n) {
    switch (reg) {
        case 0:
            return offered();
        case 4:
            return features;
        case 8:
            return queue ? 0 : pfn;
        case 12:
            return queue ? 0 : QueueSize;
        case 14:
            return queue;
        case 18:
            return status;
        case 19: {
            u8 old = isr;
            isr = 0;
            return old;
        }
        default:
            break;
    }
    // Legacy device-specific config is at offset 20 when MSI-X is absent.
    u8 cfg[IoBytes - 20]{};
    put64(cfg, disk->size() / 512);
    put32(cfg + 8, SegmentBytes);
    put32(cfg + 12, Segments);
    u32 v = 0;
    if (reg >= 20 && reg + n <= int(IoBytes))
        std::memcpy(&v, cfg + reg - 20, n);
    return v;
}

void BlockBus::Device::write(u8 reg, int n, u32 data, std::span<u8> ram) {
    switch (reg) {
        case 4:
            if (n == 4)
                features = data & offered();
            break;
        case 8:
            if (n == 4 && !queue) {
                pfn = data;
                last = used = 0;
            }
            break;
        case 14:
            if (n == 2)
                queue = u16(data);
            break;
        case 16:
            if (n == 2 && !data && (status & 4) && !(status & 0xc0) && (command & 4) && pfn)
                notify(ram);
            break;
        case 18:
            status = u8(data);
            if (!status) {
                features = pfn = queue = last = used = isr = 0;
            }
            break;
    }
}

void BlockBus::Device::notify(std::span<u8> ram) {
    // One descriptor table and available ring fit on a page. Each completion
    // consumes one entry even if the driver gives us a malformed chain.
    const u64 base = u64(pfn) * Page;
    static_assert(QueueSize * 18 + 6 <= Page && QueueSize * 8 + 6 <= Page);
    if (!within(ram, base, Page * 2)) {
        status |= 0x80;
        return;
    }
    static_assert(QueueSize == capacity);
    submit(ram, 0, base, base + QueueSize * 16, base + Page, QueueSize);
}

void BlockBus::Device::submit(std::span<u8> ram, u64 origin, u64 desc, u64 driver, u64 device,
                              unsigned count) {
    desc -= origin;
    driver -= origin;
    device -= origin;
    if (!disk || !count || count > capacity || (count & (count - 1)) || (desc & 15) || (driver & 1) ||
        (device & 3) || !within(ram, desc, count * 16) || !within(ram, driver, 4 + count * 2) ||
        !within(ram, device, 4 + count * 8)) {
        status |= 0x80;
        return;
    }
    auto* table = ram.data() + desc;
    auto* avail = ram.data() + driver;
    auto* done = ram.data() + device;
    u16 pending = u16(le16(avail + 2) - last);
    if (pending > count) {
        status |= 0x80;
        return;
    }
    if (!pending)
        return;
    for (unsigned job = 0; job < pending; job++) {
        u16 index = le16(avail + 4 + 2 * (last % count));
        u32 written = request(table, index, ram, origin, count);
        auto* element = done + 4 + 8 * (used % count);
        put32(element, index);
        put32(element + 4, written);
        ++used;
        ++last;
        put16(done + 2, used);
    }
    if (!(le16(avail) & 1))
        isr |= 1;
}

u32 BlockBus::Device::request(u8* table, u16 index, std::span<u8> ram, u64 origin, unsigned limit) {
    struct Buffer {
        u8* ptr;
        u32 length;
        bool writable;
    };

    std::array<Buffer, QueueSize> buffers;
    std::array<bool, QueueSize> seen{};
    unsigned count = 0;
    // Snapshot and bound the whole chain before any DMA. Guest buffers may
    // alias each other, the descriptor table or the completion ring.
    for (;;) {
        if (index >= limit || seen[index])
            return 0;
        seen[index] = true;
        const u8* desc = table + 16 * index;
        u64 addr = le64(desc) - origin;
        u32 len = le32(desc + 8);
        u16 flags = le16(desc + 12);
        if ((flags & ~(NEXT | WRITE)) || !within(ram, addr, len))
            return 0;
        buffers[count++] = {ram.data() + addr, len, bool(flags & WRITE)};
        if (!(flags & NEXT))
            break;
        index = le16(desc + 14);
    }
    if (count < 2)
        return 0;
    const auto& result = buffers[count - 1];
    if (!result.writable || result.length != STATUS)
        return 0;
    auto finish = [&](u8 code, u32 bytes = 0) {
        *result.ptr = code;
        return bytes + STATUS;
    };
    auto head = buffers[0];
    if (head.writable || head.length != HEADER)
        return finish(1);
    u32 type = le32(head.ptr);
    u64 sector = le64(head.ptr + 8);
    if (type == 4) {
        disk->flush();
        return finish(0);
    }
    if (type != 0 && type != 1 && type != 8)
        return finish(2);
    if (type == 1 && ro)
        return finish(1);
    u32 total = 0;
    for (unsigned i = 1; i < count - 1; i++) {
        auto& part = buffers[i];
        if (part.writable != (type != 1) || part.length > MAX_IO - total)
            return finish(1);
        total += part.length;
    }
    if (type == 8) {
        if (total < 20)
            return finish(1);
        char id[20] = "Layer Data";
        if (serial) {
            std::memset(id,0,sizeof id);
            std::memcpy(id,serial,std::min(sizeof id,std::strlen(serial)));
        } else if (ro)
            std::memcpy(id, "Layer Boot", 10);
        u32 offset = 0;
        for (unsigned i = 1; i < count - 1 && offset < 20; i++) {
            u32 size = std::min(20u - offset, buffers[i].length);
            std::memcpy(buffers[i].ptr, id + offset, size);
            offset += size;
        }
        return finish(0, 20);
    }
    if (!total || total % 512 || sector > disk->size() / 512 || total > disk->size() - sector * 512)
        return finish(1);
    u64 at = sector * 512;
    for (unsigned i = 1; i < count - 1; i++) {
        const auto& buf = buffers[i];
        if (type)
            disk->write(at, buf.ptr, buf.length);
        else
            readDisk(at, buf.ptr, buf.length);
        at += buf.length;
    }
    return finish(0, type ? 0 : total);
}
} // namespace layer

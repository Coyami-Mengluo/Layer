#pragma once
#include "media.h"
#include "tablet.h"
#include <span>

namespace layer {
// Two legacy PCI functions for the direct Linux boot path. DMA addresses are
// always offsets into Machine::ram. Host files and host addresses stay private.
class BlockBus {
    friend class Checkpoint;

    struct Device {
        Disk* disk = nullptr;
        u16 command = 1;
        u32 bar = 0, features = 0, pfn = 0;
        u16 queue = 0, last = 0, used = 0;
        u8 status = 0, isr = 0, irq = 0;
        bool ro = true;
        u32 offered() const;
        u32 config(u8 reg) const;
        void configure(u8 reg, u32 mask, u32 data);
        u32 read(u8 reg, int width);
        void write(u8 reg, int width, u32 value, std::span<u8> ram);
        void notify(std::span<u8> ram);
        u32 request(u8* table, u16 index, std::span<u8> ram);
    };

    Device devices[2]{};
    u32 address = 0;
    Device* selected();

  public:
    Tablet tablet;
    void attach(Disk* source, Disk* target, bool writableSource = false);
    bool input(u16 port, int width, u32& data);
    bool output(u16 port, int width, u32 data, int& irq, std::span<u8> ram);
};
} // namespace layer

#pragma once
#include "media.h"
#include <deque>
#include <span>

namespace layer {
// Modern virtio-input split rings. x86 uses PCI, AArch64 uses MMIO.
// Queues carry guest physical addresses. Only Layer UI events are submitted.
class VirtInput {
    friend class Checkpoint;
    static constexpr u16 capacity = 64, backlog = 64;
    // A paste can arrive in one host batch, while the driver owns all 64
    // descriptors. Keep key transitions in order, separately from motion.
    static constexpr u16 keyBacklog = 8192;

    struct Queue {
        u64 desc = 0, avail = 0, used = 0;
        u16 size = capacity, last = 0, end = 0;
        bool enabled = false;
    };

    struct Point {
        u16 x, y;
        bool down;
    };

    static constexpr u32 notify = 0x100, interrupt = 0x200, config = 0x300;
    // These are board properties, reconstructed at cold boot before restoring state.
    u64 ramBase = 0;
    bool keys = false;
    bool present = false;
    u32 bar = 0xd1000000;
    u16 command = 6;
    u8 line = 9;
    mutable u8 isr = 0;
    u8 status = 0, select = 0, subselect = 0;
    u32 deviceBank = 0, driverBank = 0, accepted[2]{};
    u16 current = 0;
    Queue queues[2];
    std::deque<Point> pending;
    bool pressed = false;
    void reset();
    void invalid();
    void configData(u8* output) const;
    bool check(Queue& q, std::span<u8> memory, unsigned& count);
    void deliver(std::span<u8> memory);
    void respond(std::span<u8> memory);
    void complete(Queue& q, std::span<u8> memory, u16 head, u32 length);
    u64 read(u32 offset, int width) const;
    void write(u32 offset, int width, u64 value, std::span<u8> memory);

  public:
    void attach(bool enabled) { present = enabled; }

    void attachMmio(bool keyboard, u64 base) {
        present = true;
        keys = keyboard;
        ramBase = base;
    }

    u32 mmioRead(u32 offset, unsigned width) const;
    void mmioWrite(u32 offset, unsigned width, u32 value, std::span<u8> memory);
    void key(int scan, bool down, std::span<u8> memory);

    bool available() const { return present; }

    bool active() const;

    // Driver's rolling available index. A pacing hint only, never a DMA address.
    int reportIndex(std::span<const u8> memory) const;

    int irq() const { return isr && !(command & 0x400) ? line : -1; }

    bool mapped(u32 address) const {
        return present && (command & 2) && bar >= 0xc0000000 && bar < 0xe0000000 && address - bar < 4096;
    }

    u32 pciRead(u8 reg) const;
    void pciWrite(u8 reg, u32 mask, u32 value);

    u64 load(u32 address, int width) const { return read(address - bar, width); }

    void store(u32 address, int width, u64 value, std::span<u8> memory) {
        write(address - bar, width, value, memory);
    }

    void contact(int x, int y, bool down, std::span<u8> memory);
};
} // namespace layer

#pragma once
#include "media.h"
#include "gpu.h"
#include "virt_input.h"
#include <span>

namespace layer {
// Two normal drives or a six-volume x86 bundle. PCI and ARM MMIO share the
// bounded request decoder. No guest descriptor contains a host address.
class BlockBus {
    friend class Checkpoint;
    friend class Arm64;
    friend struct TranslationTest;
    static constexpr unsigned capacity = 128;

    struct Device {
        Disk* disk = nullptr;
        const char* serial = nullptr;
        u16 command = 1;
        u32 bar = 0, features = 0, pfn = 0;
        u16 queue = 0, last = 0, used = 0;
        u8 status = 0, isr = 0, irq = 0;
        bool ro = true;
        struct GuestView {
            u64 start = 0;
            std::string text;
        };
        std::vector<GuestView> guestViews;
        // A read-only TAR trailer can extend past the last host sector.
        u64 guestEnd = 0;
        u64 guestSize() const { return guestEnd ? guestEnd : disk->size(); }
        void readDisk(u64 offset, u8* data, size_t bytes);
        u32 offered() const;
        u32 config(u8 reg) const;
        void configure(u8 reg, u32 mask, u32 data);
        u32 read(u8 reg, int width);
        void write(u8 reg, int width, u32 value, std::span<u8> ram);
        void notify(std::span<u8> ram);
        void submit(std::span<u8> ram, u64 origin, u64 desc, u64 driver, u64 device, unsigned count);
        u32 request(u8* table, u16 index, std::span<u8> ram, u64 origin, unsigned limit);
    };

    Device devices[6]{};
    bool useAndroidSystemAbi();
    bool useAndroidDisplay(std::span<const u8> entry);
    bool useAndroidBootStill();
    u32 address = 0;
    Device* selected();

  public:
    VirtInput tablet;
    VirtGpu gpu;
    void attach(Disk* source, Disk* target, bool writableSource = false);
    void attach(const std::array<std::unique_ptr<Disk>,6>& volumes);
    bool hasAny() const {
        for (const auto& d : devices)
            if (d.disk) return true;
        return false;
    }
    bool input(u16 port, int width, u32& data);
    bool output(u16 port, int width, u32 data, int& irq, std::span<u8> ram);
};
} // namespace layer

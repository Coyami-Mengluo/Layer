#pragma once
#include "media.h"
#include <span>

namespace layer {
// VM lifetime owns one zero-filled, page-aligned anonymous memory region.
// The CPU and the devices share a bounded view; no resizing while running.
class Memory {
    u8* bytes;
    size_t length;

  public:
    static constexpr unsigned maxMiB = 3072;
    explicit Memory(unsigned mib);
    ~Memory();
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    std::span<u8> view() const { return {bytes, length}; }
};
} // namespace layer

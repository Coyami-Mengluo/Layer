#pragma once
#include "media.h"
#include <algorithm>
#include <cstring>

namespace layer {
// A flat XRGB8888 LFB, separate from ordinary RAM and the legacy VGA aperture.
class Display {
    friend class Checkpoint;
    Bytes data;
    bool written = false;
    u32 w = 0, h = 0, first = UINT32_MAX, end = 0;

  public:
    static constexpr u32 base = 0xe0000000;

    void configure(u32 width, u32 height) {
        if (width < 320 || height < 200 || width > 1920 || height > 1920 || width * height > 1920 * 1200)
            throw Error("无效的显示分辨率");
        w = width;
        h = height;
        written = false;
        data.assign((w * h * 4 + 65535) & ~65535u, 0);
        clean();
    }

    u32 width() const { return w; }

    u32 height() const { return h; }

    u32 length() const { return u32(data.size()); }

    bool active() const { return !data.empty(); }

    bool dirty() const { return first < w * h * 4; }

    void clean() {
        first = UINT32_MAX;
        end = 0;
    }

    u32 top() const { return dirty() ? first / (w * 4) : 0; }

    u32 bottom() const { return dirty() ? std::min(h, (end + 4 * w - 1) / (w * 4)) : 0; }

    const u8* bytes() const { return data.data(); }

    u64 read(u32 address, int n) const {
        u32 offset = address - base;
        if (n < 1 || n > 8 || u64(offset) + n > data.size())
            return UINT64_MAX;
        u64 bits = 0;
        std::memcpy(&bits, data.data() + offset, n);
        return bits;
    }

    void write(u32 address, int n, u64 bits) {
        u32 offset = address - base;
        if (n < 1 || n > 8 || u64(offset) + n > data.size())
            return;
        std::memcpy(data.data() + offset, &bits, n);
        written = true;
        first = std::min(first, offset);
        end = std::max(end, offset + n);
    }
};
} // namespace layer

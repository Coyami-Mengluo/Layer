#pragma once
#include "media.h"
#include <algorithm>
#include <cstring>

namespace layer {
// A flat XRGB8888 LFB, separate from ordinary RAM and the legacy VGA aperture.
class Display {
    friend class Checkpoint;
    friend class VirtGpu;
    Bytes data;
    bool written = false;
    u32 w = 0, h = 0, first = UINT32_MAX, end = 0;
    u32 beginX=UINT32_MAX,endX=0;
    void damage(u32 x0,u32 y0,u32 x1,u32 y1){
        written=true;
        first=std::min(first,y0*w*4);
        end=std::max(end,y1*w*4);
        beginX=std::min(beginX,x0);
        endX=std::max(endX,x1);
    }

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
        beginX=UINT32_MAX;
        endX=0;
    }

    u32 top() const { return dirty() ? first / (w * 4) : 0; }

    u32 bottom() const { return dirty() ? std::min(h, (end + 4 * w - 1) / (w * 4)) : 0; }

    u32 left() const {return dirty() && beginX<w ? beginX : 0;}
    u32 right() const {return dirty() ? (endX?endX:w) : 0;}

    // The destination is a persistent full-stride mirror. The GPU can send
    // just the changed rectangle on GL ES 3 or EXT_unpack_subimage, or read
    // complete scanlines from the same buffer on older devices.
    u64 stage(u8* target,size_t bytes,bool refresh){
        if(!active() || (!refresh && !dirty()))return 0;
        if(!target || bytes!=size_t(w)*h*4)return UINT64_MAX;
        u32 x0=refresh?0:left(),x1=refresh?w:right();
        u32 y0=refresh?0:top(),y1=refresh?h:bottom();
        if(x1-x0==w){
            size_t start=size_t(y0)*w*4;
            std::memcpy(target+start,data.data()+start,size_t(y1-y0)*w*4);
        }else for(unsigned y=y0;y<y1;++y){
            size_t start=(size_t(y)*w+x0)*4;
            std::memcpy(target+start,data.data()+start,(x1-x0)*4);
        }
        clean();
        return u64(x0)<<48 | u64(x1)<<32 | u64(y0)<<16 | y1;
    }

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
        beginX=0;
        endX=w;
        first = std::min(first, offset);
        end = std::max(end, offset + n);
    }
};
} // namespace layer

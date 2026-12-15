#pragma once
#include "media.h"
#include <functional>
#include <span>

namespace layer {class VirtGpu;}

namespace layer::gfx {
struct Segment {
    u64 address;
    u32 length;
};

struct Upload {
    u32 x,y,z,width,height,depth;
    u64 offset;
    u32 level,stride,layerStride;
};

struct Statistics {
    u64 batches=0,draws=0,readbacks=0,vertices=0,errors=0;
    u64 bufferedDraws=0,bufferBytes=0;
    u64 textureBytes=0,subImageBytes=0,readbackBytes=0;
    u64 handoffs=0;
};

// Opt-in 3D command processor. All host rendering runs on a single private
// EGL thread. The caller holds the bus until a request has been consumed, so
// no guest DMA address or loaned packet outlives the request.
class Scene {
    friend class ::layer::VirtGpu;
    struct Owner;
    std::unique_ptr<Owner> owner;
    // Synchronous: the entire drain, including responses, finishes before
    // returning. Nested scene requests still report their own errors.
    void drain(const std::function<void()>& requests);
  public:
    static constexpr u32 capBytes=77*4;
    static void capabilities(u8* destination);
    Scene();
    ~Scene();
    void reset();
    bool create(const u8* params);
    void release(u32 id);
    bool context(u32 id,bool create);
    bool reference(u32 context,u32 resource,bool add);
    bool transfer(u32 id,const Upload& rect,std::span<const Segment>,std::span<u8>,bool toHost);
    bool scan(u32 id,Bytes& pixels,u32 x,u32 y,u32 width,u32 height);
    bool window(void* nativeWindow);
    bool display(u32 id,u32 x,u32 y,u32 width,u32 height);
    bool submit(u32 context,std::span<const u8>);
    Statistics stats() const;
    const std::string& message() const;
    const std::string& device() const;
};
} // namespace layer::gfx

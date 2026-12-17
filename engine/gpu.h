#pragma once
#include "media.h"
#include "scene.h"
#include <map>
#include <span>

namespace layer {
class Display;

// Modern VirtIO GPU. Resources, queue memory and the scanout are independent:
// TRANSFER uploads pixels, SET_SCANOUT selects a region, FLUSH publishes it.
class VirtGpu {
    friend class Checkpoint;
    friend struct GraphicsTest;
    static constexpr u16 slots = 256;
    static constexpr u32 virgl=1,edid = 1u<<1;
    static constexpr unsigned byteLimit=128u<<20, resourceLimit=256, scatterLimit=16384;
    static constexpr unsigned packetLimit=512u<<10;
    struct Ring {
        u64 desc=0, available=0, used=0;
        u16 size=slots, read=0, written=0;
        bool enabled=false;
    };
    struct Rect { u32 x=0,y=0,w=0,h=0; };
    using Segment=gfx::Segment;
    struct Resource {
        u32 format=0,w=0,h=0;
        Bytes pixels;
        std::vector<Segment> pages;
        bool rendered=false;
        u8 uploadBytes=0;
        bool fits(Rect r) const {
            return r.w && r.h && r.x<=w && r.y<=h && r.w<=w-r.x && r.h<=h-r.y;
        }
    };
    Display* output=nullptr;
    std::unique_ptr<gfx::Scene> scene;
    u32 features()const{return (scene?virgl:0)|edid;}
    bool stream=false,streamDirty=false;
    bool sync(u32 id,Resource&,Rect,bool allowStream=false);
    u32 bar=0xd2000000;
    u64 ramBase=0;
    u16 command=6;
    u8 line=14;
    mutable u8 isr=0;
    u8 status=0;
    u32 deviceBank=0,driverBank=0,accepted[2]{};
    u16 select=0;
    Ring rings[2];
    // Only 24 response bytes can be returned by the deferred commands.
    // Even one-byte scatter segments have a fixed upper bound.
    struct Completion {
        std::shared_ptr<gfx::Work> work;
        std::array<Segment,24> replies;
        u16 head;
    };
    std::array<Completion,gfx::Scene::depth> pending;
    unsigned first=0,waiting=0;
    std::shared_ptr<gfx::Work> snapshot(const Bytes&,std::span<const u8>);
    void complete(Ring&,u16 head,u32 bytes,std::span<u8>);
    std::map<u32,Resource> objects;
    u32 allocated=0, selected=0, cursor=0, cursorX=0,cursorY=0,hotX=0,hotY=0;
    Rect region;
    u64 submitted=0, frames=0, rejected=0;
    static bool validFormat(u32 format);
    void reset();
    void notify(unsigned which,std::span<u8> ram);
    bool submit(bool pointer,Ring& q,u16 head,std::span<u8> ram,Bytes& packet,bool defer);
    Bytes execute(const Bytes& request,bool pointer,std::span<u8> ram);
    bool transfer(Resource&, Rect rect,u64 offset,std::span<const u8> ram);
    void present(Rect damage,bool cursorOnly=false);
    void disableScanout();
    void moveCursor(const Bytes& request);

  public:
    void attach(Display& display,bool accelerated=false);
    void attachMmio(u64 base){ramBase=base;}
    u32 mmioRead(u32 offset,unsigned size) const;
    void mmioWrite(u32 offset,unsigned size,u32 value,std::span<u8> ram);
    bool poll(std::span<u8> ram,bool wait=false);
    bool busy()const{return waiting!=0;}
    const gfx::Scene* renderer()const{return scene.get();}
    bool present() const {return output!=nullptr;}
    bool scanning() const {return selected!=0;}
    // Only the host can supply a native surface. A failed stream is
    // materialised back into Display before returning to the CPU path.
    bool window(void* nativeWindow);
    // Low two bits select the update. A cursor bitmap can accompany either
    // kind of direct update. Keep in sync with FrameStream.java.
    enum Publish { Unchanged=0, Frame=1, Staged=2, PointerOnly=3, NewShape=4 };
    int publish(bool refresh,std::span<u8> pointer);
    // Cursor-only direct updates still get the regular 60 Hz poll. They
    // need no scanout transfer and must not consume the next damage slot.
    bool cursorOnly() const {
        return stream && selected && !streamDirty && objects.at(selected).rendered;
    }
    u64 frameCount() const {return frames;}
    u64 requests() const {return submitted;}
    u64 errors() const {return rejected;}
#ifdef LAYER_PROFILE
    profile::Control control;
#endif
    bool mapped(u32 address) const {
        return output && (command&2) && bar>=0xc0000000 && bar<0xe0000000 && address-bar<4096;
    }
    int irq() const {return isr && !(command&0x400) ? line : -1;}
    u32 pciRead(u8 reg) const;
    void pciWrite(u8 reg,u32 mask,u32 value);
    u64 load(u32 address,int width) const;
    void store(u32 address,int width,u64 value,std::span<u8> ram);
};
} // namespace layer

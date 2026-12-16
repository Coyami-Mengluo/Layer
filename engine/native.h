#pragma once
#include "media.h"
#include <array>
#include <atomic>
#include <cstring>
#include <memory>

namespace layer {
class LongCpu;

struct Xmm {
    std::array<u8,16> b{};

    template<class T> T get(int i=0) const {
        T v;
        std::memcpy(&v,b.data()+i*sizeof(T),sizeof(T));
        return v;
    }
    template<class T> void put(int i,T value) {
        std::memcpy(b.data()+i*sizeof(T),&value,sizeof(T));
    }
};

// The native ABI contains no guest-controlled host pointers. Page entries are
// installed by the ordinary MMU only after checking all access permissions.
struct Registers {
    u64 q[16]{}, ip=0, flags=2, start=0;
    const u8* code=nullptr;
    u64 fs=0,gs=0;
    alignas(16) Xmm xmm[16]{};
};
struct FastPage {
    u64 match=0;
    u8* host=nullptr;
};
static_assert(sizeof(FastPage)==16);
// Each half covers a 16 MiB stride before direct-map aliasing. Total:
// 128 KiB per vCPU, including the distinct write-permission entries.
constexpr unsigned fastPages=4096;

struct TranslationStats {
    u64 instructions=0,entries=0,compiled=0,misses=0;
    u64 linked=0,nativeLinks=0;
    bool unavailable=false;
};

// Host-only, scoped to one uninterrupted, write-protected fetch page. No pointer
// survives a code publication, a page change or a return to the interpreter.
struct NativeEdge {
    struct Exit {NativeEdge* last;u64 balance;};
    u64 ip;
    const u8* target;
    u64 charge;
    NativeEdge* next;
    Exit* outcome;
    const std::atomic<u32>* gate;
};

// One arena per virtual CPU. Only this CPU publishes or executes its blocks.
// At most one small group of pages is writable, never executable at that time.
class CodeArena {
    static constexpr unsigned size=16u<<20,unit=16384;
    u8* memory=nullptr;
    // Monotonic offsets distinguish old machine code from a newer block
    // using the same physical slot. A 16 KiB unit is recycled as a
    // whole, but may be sealed progressively on smaller host pages.
    u64 next=0,closed=0,oldest=0;
    unsigned granularity=unit;
    static unsigned index(u64 at){return unsigned(at)&(size-1);}
    bool protect(unsigned offset,unsigned length,bool write);
  public:
    CodeArena()=default;
    CodeArena(const CodeArena&)=delete;
    CodeArena& operator=(const CodeArena&)=delete;
    ~CodeArena();
    u64 publish(const u8* bytes,unsigned length);
    bool expired(u64 at) const {return at<oldest;}
    bool ready(u64 at) const {return at<closed && !expired(at);}
    const u8* entry(u64 at) const {return memory+index(at);}
    bool seal();
};

// Keys are the first eight bytes plus a byte-for-byte source check. No
// machine code or host pointers appear in a disk, image or hibernation file.
class BlockCache {
    friend class Translator;
    friend class LongCpu;
    struct Entry {
        static constexpr u8 vectorBit=128,sharedBit=64,edgeBit=32,conditionMask=31;
        static constexpr u8 direct=254,slow=255;
        u64 code=0;
        u64 key=0;
        i32 jump=0;
        u8 length=0,count=0,condition=0,heat=0;
    };
    static constexpr unsigned slots=65536;
    std::array<Entry,slots> blocks{};
    CodeArena arena;
    // Only valid within one protected, uninterrupted code page. Valid bits
    // are reset before publishing or changing pages; no persistent RAM tags
    // or host branch destinations are ever exposed to the guest.
    struct Chain {
        struct Link : NativeEdge {const Entry* entry;};
        std::array<Link,64> links;
        u64 valid=0;
        Link* prior=nullptr;
        NativeEdge::Exit outcome;
        void clear(){valid=0;prior=nullptr;}
    };
    const Entry* lookup(LongCpu&,unsigned budget,Chain*);
    unsigned execute(LongCpu&,unsigned budget,Chain*,u64 token);
  public:
    TranslationStats stats;
    unsigned execute(LongCpu&,unsigned budget);
};
} // namespace layer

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
#ifdef LAYER_PROFILE
    u64 turnProbes=0,turnHits=0,crossRuns=0;
#endif
    bool unavailable=false;
};

// Host-only. Local edges last one uninterrupted page visit. Rotating vCPUs
// may also link protected pages within a single validated execute domain.
struct NativeEdge {
    // Only validated, host-owned descriptors are published. A new
    // execute domain retires every indexed destination in O(1).
    struct Destination {NativeEdge* edge;u64 domain;};
    struct Exit {
        NativeEdge* last;
        u64 balance;
        Destination* index=nullptr;
        u64 domain=1;
    };
    static constexpr unsigned targets=8192;
    static unsigned bucket(u64 pc){return unsigned(pc^(pc>>13))&(targets-1);}
    u64 ip;
    const u8* target;
    u64 charge;
    NativeEdge* next;
    Exit* outcome;
    const std::atomic<u32>* gate;
    NativeEdge* alternate;
};

// One arena per virtual CPU. Only this CPU publishes or executes its blocks.
// At most one small group of pages is writable, never executable at that time.
class CodeArena {
    static constexpr unsigned unit=16384;
    const unsigned size;
    u8* memory=nullptr;
    // Monotonic offsets distinguish old machine code from a newer block
    // using the same physical slot. A 16 KiB unit is recycled as a
    // whole, but may be sealed progressively on smaller host pages.
    u64 next=0,closed=0,oldest=0;
    unsigned granularity=unit;
    unsigned index(u64 at) const {return unsigned(at)&(size-1);}
    bool protect(unsigned offset,unsigned length,bool write);
  public:
    explicit CodeArena(bool desktop=false):size((desktop?64u:16u)<<20){}
    CodeArena(const CodeArena&)=delete;
    CodeArena& operator=(const CodeArena&)=delete;
    ~CodeArena();
    u64 publish(const u8* bytes,unsigned length);
    bool expired(u64 at) const {return at<oldest;}
    u64 retirement() const {return oldest;}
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
        u64 code,key;
        i32 jump;
        u8 length,count,condition,heat;
    };
    const unsigned slotMask;
    std::unique_ptr<Entry[]> blocks;
    CodeArena arena;
    // The content table is replaceable even on a lookup miss. Links own
    // their immutable descriptor, never a pointer into a replaceable set.
    struct Link : NativeEdge {Entry entry;};
    struct TurnCache {
        struct Slot : Link {
            u64 window,domain;
            u32 physical,generation;
        };
        static constexpr unsigned capacity=16384;
        std::array<Slot,capacity> map{};
        struct Context {
            std::array<NativeEdge::Destination,NativeEdge::targets> targets{};
            NativeEdge::Exit outcome;
            Context(){outcome.index=targets.data();}
        };
        // Separate per-(user, cr0.TS) execute domains so syscalls and
        // interrupts (ring 3 <-> ring 0) do not wipe each other's links.
        std::array<Context,4> contexts{};
        u64 window=0;
        unsigned active=0;
        TurnCache(){
            for(unsigned i=0;i<contexts.size();++i)
                contexts[i].outcome.domain=i+1;
        }
        Context& current(){return contexts[active];}
        // On a domain change no old edge is reachable. Revalidating a
        // source ALWAYS clears next before it becomes a possible root.
        void unlink(){
            for(auto& ctx:contexts)ctx.outcome.domain+=4;
        }
        void select(u64 stamp,unsigned context){
            active=((context&3)?1u:0u)|((context&8)?2u:0u);
            if(stamp!=window){
                window=stamp;unlink();
            }
        }
    };
    std::unique_ptr<TurnCache> turns;
    struct Chain {
        std::array<Link,64> links;
        u64 valid=0;
        Link* prior=nullptr;
        NativeEdge::Exit outcome;
        TurnCache* hot=nullptr;
        u32 physical=0,generation=0;
        void clear(){valid=0;prior=nullptr;}
    };
    const Entry* lookup(LongCpu&,unsigned budget,Chain*);
    unsigned execute(LongCpu&,unsigned budget,Chain*,u64 token);
  public:
    explicit BlockCache(bool desktop=false)
        :slotMask((desktop?262144u:65536u)-1),
         blocks(new(std::nothrow) Entry[slotMask+1]{}),arena(desktop){}
    TranslationStats stats;
    unsigned execute(LongCpu&,unsigned budget);
};
} // namespace layer

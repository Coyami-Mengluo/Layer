#pragma once
#ifdef LAYER_PROFILE
#include "media.h"
#include <chrono>
#if defined(LAYER_CPU_PROFILE)
#include <array>
#include <atomic>
#endif

namespace layer::profile {
inline u64 now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Timer {
    u64& total;
    const u64 start = now();
    ~Timer() { total += now() - start; }
};

#ifdef LAYER_CPU_PROFILE
// One writer only, the VM thread executing two *sequential* vCPUs. The
// observer never accesses registers, guest memory or non-atomic counters.
enum Phase : unsigned { Idle, Schedule, DispatchLoop, Lookup, Verify, Native,
    Compile, Arena, Cached, Step, Walk, Flush, Unwind, Interrupt, Io, PhaseCount };
struct CpuCounts {
    u64 direct=0,cached=0,slow=0,prefix=0,guards[8]{},calls=0;
    u64 attempts=0,cold=0,refused=0,rejects=0,expired=0,seals=0;
    u64 verified=0,changed=0,pages=0,fetchMiss=0,walks=0,flushes=0,cr3=0;
    u64 faults=0,throwNs=0,irq=0,io=0,cacheDecode=0;
    // map (primary / 0f / 0f38 / 0f3a / VEX forms), prefix, opcode.
    // All buckets are emitted, so a merged Top 20 is exact.
    std::array<u32,8192> ops{};
};
struct CpuMeter {
    alignas(64) std::atomic<unsigned> phase{Idle};
    alignas(64) CpuCounts count;
    u64 throwing=0;
    unsigned op=0;
    void mark(Phase p){phase.store(p,std::memory_order_relaxed);}
    void opcode(unsigned map,unsigned pp,unsigned code){op=(map*4+pp)*256+code;}
    void pageFault(){
        ++count.faults;
        throwing=now();
        mark(Unwind);
    }
    void caught(){
        if(throwing){count.throwNs+=now()-throwing;throwing=0;}
        mark(Schedule);
    }
};
struct Section {
    CpuMeter* meter;
    unsigned prior=Idle;
    Section(CpuMeter* m,Phase p):meter(m){
        if(m){prior=m->phase.load(std::memory_order_relaxed);m->mark(p);}
    }
    ~Section(){
        if(meter && !meter->throwing)meter->phase.store(prior,std::memory_order_relaxed);
    }
};
#define LAYER_SCOPE(m,p) ::layer::profile::Section cpuSection(m,::layer::profile::p)
#define LAYER_COUNT(m,expr) do { if(m){ (m)->count.expr; } } while(false)
#else
#define LAYER_SCOPE(m,p) ((void)0)
#define LAYER_COUNT(m,expr) ((void)0)
#endif

// Written by one lane only. Collected after every lane has parked.
struct Lane {
    u64 serialize=0, waitNs=0, checkpoints=0, parkNs=0, faults=0;
    u64 parallelBlocks=0, parallelLinks=0;
};
struct Dispatch {
    u64 rounds=0, parallel=0, small=0, extended=0, limited=0, clipped=0;
    u64 lanes=0, offered=0, parallelSteps=0, parallelNs=0, early=0, extraTicks=0;
};
// Only the bus owner, which can be the EGL thread during a grouped kick.
struct Control {
    u64 grouped=0, groupNs=0, fenced=0, fenceNs=0, waits=0, waitNs=0;
    u64 submits=0, transfers=0, flushes=0, selections=0, resizes=0;
    u32 width=0, height=0;
};
struct Render {
    u64 jobNs=0, asyncNs=0, handoffNs=0, displays=0, displayNs=0;
    u64 targetChanges=0;
    u64 reads3d=0,small3d=0,readPixels3d=0,scanReads=0,prefetched=0;
    u64 bgra=0,bgrx=0,rgba=0,rgbx=0,sameImage=0;
    u32 lastId=0,readW=0,readH=0,sourceW=0,sourceH=0;
    u32 w=0, h=0;
    void target(u32 width, u32 height) {
        targetChanges += width != w || height != h;
        w=width;
        h=height;
    }
};
} // namespace layer::profile
#else
#define LAYER_SCOPE(m,p) ((void)0)
#define LAYER_COUNT(m,expr) ((void)0)
#endif

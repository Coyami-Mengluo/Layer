#pragma once
#ifdef LAYER_PROFILE
#include "media.h"
#include <chrono>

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
#endif

#include "vm.h"
#ifdef __ANDROID__
#include <pthread.h>
#include <unistd.h>
#endif

namespace layer {
#ifdef __ANDROID__
// Called on the VM thread between dispatches. Lane threads remain alive
// until cluster teardown, even when a guest CPU is temporarily offline.
unsigned Machine::performanceThreads(std::span<int> ids){
    unsigned count=0;
    auto add=[&](int tid){if(tid>0 && count<ids.size())ids[count++]=tid;};
    add(gettid());
    if(auto* scene=gpu().renderer())add(scene->threadId());
    if(cluster)for(auto& lane:cluster->lanes)
        if(lane.thread.joinable())add(pthread_gettid_np(lane.thread.native_handle()));
    return count;
}
#endif
namespace {
// The backing allocation is page aligned. During a concurrent slice all
// overlapping RAM accesses, including instruction fetch and page-table walks,
// use the same aligned 64-bit atomic objects. Single-core execution and
// devices outside a slice retain their ordinary byte-addressable view.
const u64* alignedWord(const u8* p) {
    return reinterpret_cast<const u64*>(reinterpret_cast<uintptr_t>(p)&~uintptr_t(7));
}

inline void relax(unsigned& n) {
    if (++n>80) {
        std::this_thread::yield();
        n=0;
    } else {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
}
} // namespace

void LongCpu::sharedWrite(u8* p,int n,u64 v) {
    auto* word=const_cast<u64*>(alignedWord(p));
    unsigned offset=unsigned(reinterpret_cast<uintptr_t>(p)&7);
    if (!offset && n==8) {
        __atomic_store_n(word,v,__ATOMIC_RELEASE);
        return;
    }
    for(;;) {
        int take=std::min(n,8-int(offset));
        u64 change=mask(take)<<(offset*8);
        u64 bits=(v<<(offset*8))&change;
        u64 old=__atomic_load_n(word,__ATOMIC_RELAXED);
        while(!__atomic_compare_exchange_n(word,&old,(old&~change)|bits,true,
                    __ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {}
        n-=take;
        if(!n) break;
        ++word;offset=0;v>>=take*8;
    }
}

// Bits 0..7 mark running CPUs. Each request removes its own bit and adds
// busRequest, so concurrent requesters cannot wait for one another's bit.
// Once all running CPUs are parked, only the holder of bit 8 may touch the
// bus. Split LOCK/XCHG, DMA, MMIO and port accesses use this protocol.
// Locked operations inside a single word use a full-barrier CAS instead.
void LongCpu::reserve() {
#ifdef LAYER_PROFILE
    ++samples.serialize;
    profile::Timer waiting{samples.waitNs};
#endif
    const u32 bit=1u<<core;
    gate->fetch_add(busRequest-bit);
    unsigned n=0;
    for(;;) {
        u32 value=gate->load();
        if(!(value&(busRequest-1)) && gate->compare_exchange_weak(value,value+busOwner))break;
        relax(n);
    }
    reserved=true;
}

void LongCpu::release() {
    reserved=false;
    gate->fetch_sub(busRequest+busOwner-(1u<<core));
}

void LongCpu::checkpoint() {
#ifdef LAYER_PROFILE
    ++samples.checkpoints;
    profile::Timer parked{samples.parkNs};
#endif
    const u32 bit=1u<<core;
    gate->fetch_sub(bit);
    unsigned n=0;
    for(;;) {
        u32 value=gate->load();
        if(value<busRequest && gate->compare_exchange_weak(value,value+bit))return;
        relax(n);
    }
}

void CpuCluster::work(unsigned id,unsigned instructions) noexcept {
    LongCpu& c=*cores[id];
    c.gate=&gate;
    try {
        c.slice(instructions);
    } catch (...) {
        lanes[id].error=std::current_exception();
    }
    if (c.reserved)c.release();
    c.gate=nullptr;
    gate.fetch_sub(1u<<id);
}

#ifdef LAYER_PROFILE
profile::Lane Machine::collectLanes(){
    profile::Lane sum{};
    auto collect=[&](LongCpu* c) {
        if(!c)return;
        auto& s=c->samples;
        sum.serialize+=s.serialize;sum.waitNs+=s.waitNs;sum.faults+=s.faults;
        sum.checkpoints+=s.checkpoints;sum.parkNs+=s.parkNs;
        sum.parallelBlocks+=s.parallelBlocks;sum.parallelLinks+=s.parallelLinks;
        s={};
    };
    collect(longCpu.get());
    if(cluster)for(unsigned i=1;i<cluster->count;++i)collect(cluster->cores[i]);
    return sum;
}
#endif

void CpuCluster::worker(unsigned id) {
    auto& command=lanes[id].order;
    for(;;){
        unsigned n=command.load(std::memory_order_acquire);
        if(!n) {
            command.wait(0,std::memory_order_acquire);
            continue;
        }
        if(n==~0u)return;
        work(id,n);
        command.store(0,std::memory_order_release);
        command.notify_one();
    }
}

CpuCluster::~CpuCluster() {
    for(auto& l:lanes) {
        if(l.thread.joinable()){
            l.order.store(~0u,std::memory_order_release);
            l.order.notify_one();
            l.thread.join();
        }
    }
}

void CpuCluster::publishCodePages(){
    bool added=false;
    for(unsigned id=0;id<count;++id){
        auto& c=*cores[id];
        for(unsigned i=0;i<c.pendingCount;++i){
            auto& gen=codePages[c.pendingCode[i]];
            if(!(gen&1)){++gen;added=true;}
        }
        c.pendingCount=0;
    }
    // Revoke stale aliases, including dormant CPUs, before waking workers.
    // No change to the architectural TLB or its execute/permission checks.
    if(added)for(unsigned id=0;id<count;++id)cores[id]->invalidateFast();
}

void CpuCluster::dispatch(const std::array<unsigned,maxCores>& active, unsigned n,unsigned instructions) {
    if(!n)return;
    if(n==1) {
        cores[active[0]]->slice(instructions);
        return;
    }
    // Do all potentially throwing thread creation before publishing work.
    u32 bits=0;
    for(unsigned i=0;i<n;++i){
        const unsigned id=active[i];
        bits|=1u<<id;
        if(i && !lanes[id].thread.joinable())
            lanes[id].thread=std::thread(&CpuCluster::worker,this,id);
    }
    publishCodePages();
    gate.store(bits);
    for(unsigned i=1;i<n;++i){
        auto& order=lanes[active[i]].order;
        order.store(instructions,std::memory_order_release);
        order.notify_one();
    }
    work(active[0],instructions);
    for(unsigned i=1;i<n;++i){
        auto& order=lanes[active[i]].order;
        unsigned pending=order.load(std::memory_order_acquire);
        while(pending){
            order.wait(pending,std::memory_order_acquire);
            pending=order.load(std::memory_order_acquire);
        }
    }
    for(unsigned i=0;i<n;++i){
        auto& error=lanes[active[i]].error;
        if(error)std::rethrow_exception(error);
    }
}
} // namespace layer

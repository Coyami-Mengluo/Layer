#include "vm.h"
#include <chrono>
#include <sstream>

namespace layer {
LongCpu::LongCpu(Machine& b, unsigned id, CpuCluster* g, u32 mask)
    : bus(b), group(g), core(id), userTickMask(mask), tickMask(mask==liveTickMask?mask:0) {}

CpuCluster::CpuCluster(Machine& m, unsigned n) : vm(m),count(n),codePages(m.ram.size()>>12) {
    if (!m.longCpu || n<2 || n>maxCores)
        throw Error("无效的多核配置");
    cores[0]=m.longCpu.get();
    cores[0]->group=this;
    for (unsigned i=1;i<n;++i) {
        secondary[i-1].reset(new LongCpu(vm,i,this,cores[0]->userTickMask));
        cores[i]=secondary[i-1].get();
    }
    describe();
}

// Intel MP 1.4: floating pointer in the reserved BIOS region and a PCMP
// table. Legacy interrupt sources stay on the 8259 (noapic), the local APIC
// handles timers, interprocessor interrupts, INIT and SIPI.
void CpuCluster::describe() {
    constexpr unsigned fp=0xf1000, table=0xf1100;
    auto check=[](u8* p, unsigned n){
        u8 sum=0;
        while(n--) sum-=*p++;
        return sum;
    };
    u8* f=vm.ram.data()+fp;
    std::memset(f,0,16);
    std::memcpy(f,"_MP_",4);
    put32(f+4,table);
    f[8]=1; f[9]=4; f[10]=check(f,16);
    u8* h=vm.ram.data()+table;
    std::memset(h,0,1024);
    std::memcpy(h,"PCMP",4);
    h[6]=4;
    std::memcpy(h+8,"Layer   Layer PC    ",20);
    put32(h+36,LocalApic::base);
    u8* entry=h+44;
    unsigned entries=0;
    for(unsigned i=0;i<count;++i) {
        entry[1]=u8(i);entry[2]=0x14;entry[3]=i?1:3;
        put32(entry+4,0x6f6);
        put32(entry+8,0x1789ab7f);
        entry+=20; ++entries;
    }
    entry[0]=1;
    std::memcpy(entry+2,"ISA   ",6);
    entry+=8; ++entries;
    entry[0]=2; entry[1]=u8(count); entry[2]=0x11; entry[3]=1;
    put32(entry+4,0xfec00000);
    entry+=8; ++entries;
    for(unsigned i=0;i<16;++i) {
        if(i==2) continue;
        entry[0]=3;entry[5]=u8(i);entry[6]=u8(count);entry[7]=i?u8(i):2;
        entry+=8; ++entries;
    }
    for(unsigned i=0;i<2;++i) {
        entry[0]=4;entry[1]=i?1:3;entry[6]=0xff;entry[7]=u8(i);
        entry+=8; ++entries;
    }
    put16(h+34,u16(entries));
    put16(h+4,u16(entry-h));
    h[7]=check(h,unsigned(entry-h));
}

unsigned CpuCluster::online() const {
    return unsigned(std::count(state.begin(),state.begin()+count,u8(2)));
}

std::string CpuCluster::status() const {
    std::ostringstream s;
    s<<"SMP "<<online()<<"/"<<count<<" parallel="<<parallelSteps;
    for(unsigned i=0;i<count;++i){
        const auto& c=*cores[i];
        s<<" cpu"<<i<<"="<< c.retired << (c.asleep?"h":"") << ":" << std::hex<<c.ip<<std::dec;
    }
    s<<" "<<cores[selected]->status();
    return s.str();
}

void CpuCluster::send(unsigned from,u32 icr) {
    reschedule();
    unsigned mode=(icr>>8)&7,shorthand=(icr>>18)&3,dest=local[from].target>>24;
    for(unsigned i=0;i<count;++i){
        bool hit=shorthand==1 ? i==from : shorthand==2 ? true : shorthand==3 ? i!=from :
            dest==255 || ((icr&2048) ? !!((local[i].logical>>24)&dest) : i==dest);
        if(!hit) continue;
        switch(mode){
            case 0:
            case 1:
                local[i].post(icr&255);
                if (mode==1) return;
                break;
            case 5:
                // A level deassert is not another reset.
                if(i && (!(icr&0x8000)||(icr&0x4000))){
                    state[i]=1;
                    local[i]={};
                }
                break;
            case 6:
                if(i && state[i]==1) {
                    vector[i]=u8(icr);
                    state[i]=3;
                }
                break;
        }
    }
}

// The ordinary 16/32-bit interpreter is dormant during long-mode execution.
// Reuse it for the bounded SIPI trampoline, on the same machine RAM, while all
// other cores are at a dispatch boundary. Do not assume Linux trampoline offsets.
void CpuCluster::start(unsigned id) {
    auto& m=vm;
    ++m.codeWindow;
    selected=id;
    secondary[id-1].reset(new LongCpu(m,id,this,cores[0]->userTickMask));
    LongCpu& c=*(cores[id]=secondary[id-1].get());
    std::fill_n(m.r,8,0);
    m.r[DX]=0x6f6;
    for(auto& s:m.seg) s=Segment{};
    m.cr0=0x60000010;m.cr2=m.cr3=m.cr4=0;m.efer=0;
    m.gdtr={0,0xffff};m.idtr={0,0x3ff};
    m.flags=2;m.inhibit=0;m.halted=false;
    m.ip=0;
    m.loadSeg(CS,u16(vector[id])<<8);
    m.resetTranslations();
    for (unsigned step=0;step<4096;++step) {
        try {
            m.step();
        } catch(Fault f) {
            throw Error("AP"+std::to_string(id)+" 实模式异常 "+std::to_string(f.number)
                    +"，位置 "+std::to_string(m.seg[CS].base+m.startIp));
        }
        if(m.halted || m.stopped)break;
        if((m.cr0&0x80000000) && (m.cr4&32) && (m.efer&0x100)) {
            for(unsigned j=0;j<8;++j)c.q[j]=m.r[j];
            c.ip=m.ip; c.flags=m.flags;c.cr0=m.cr0;c.cr3=m.cr3;c.cr4=m.cr4;
            c.efer=m.efer|0x400;
            c.gdtr=m.gdtr.address;c.gdtrLimit=m.gdtr.limit;
            c.idtr=m.idtr.address;c.idtrLimit=m.idtr.limit;
            c.cs=m.seg[CS].selector;c.ss=m.seg[SS].selector;c.ds=m.seg[DS].selector;
            c.es=m.seg[ES].selector;c.fsSel=m.seg[FS].selector;c.gsSel=m.seg[GS].selector;
            c.compat32=!(m.seg[CS].access&0x2000);
            c.tickMask=cores[0]->tickMask;
            c.currentTick=m.ticks;
            c.retired=step+1;
            state[id]=2;
            return;
        }
    }
    throw Error("辅助核心未能进入长模式");
}

void CpuCluster::prepare(unsigned index) {
    auto& c=*cores[index]; auto& ap=local[index];
    c.currentTick=vm.ticks;
    c.completed=0;
    c.delivery=-1;
    ap.poll(vm.ticks);
    if(!(c.flags&IF) || c.inhibit) return;
    c.delivery=ap.take(true);
    if (c.delivery<0 && !index) {
        int v=vm.master.take(true);
        if(v==2){
            int s=vm.slave.take(true);
            c.delivery=vm.slave.base+(s<0?7:s);
        }else if(v>=0)c.delivery=vm.master.base+v;
    }
}

bool CpuCluster::idle() {
    u64 when=!(vm.master.mask&1)?vm.nextTick:UINT64_MAX;
    for(unsigned i=0;i<count;++i) {
        if(state[i]==3)return true;
        if(state[i]!=2)continue;
        auto& ap=local[i];
        if((cores[i]->flags&IF) && (ap.take(false)>=0 || (!i && vm.master.take(false)>=0)))
            return true;
        if((cores[i]->flags&IF) && ap.enabled && !(ap.lvt[0]&65536))
            when=std::min(when,ap.deadline);
    }
    if(when==UINT64_MAX || when<=vm.ticks)return false;
    if(vm.cooperative)vm.idleTicks+=when-vm.ticks;
    vm.ticks=when;
    return vm.idleTicks<vm.idleQuantum;
}

// Derive a floor from time *inside* this dispatch. Do not queue debt across
// suspend, HLT, disk waits or frame presentation. Target half real time,
// with a bound relative to retired work and at most 1 ms of extra time.
u64 CpuCluster::interactiveAdvance(u64 elapsed,u64 ns,u64 remaining,unsigned boost){
    if(!elapsed || remaining<=elapsed || (boost!=4 && boost!=8))return elapsed;
    const u64 wall=std::min<u64>(ns,1000000000)*19090912/2000000000;
    return std::max(elapsed,std::min({wall,elapsed*boost,elapsed+19090,remaining}));
}

void CpuCluster::run(unsigned budget) {
    vm.halted=false;
    try {
        unsigned jumps=0;
        const bool pace=vm.desktopBoost && vm.cooperative && vm.graphics3D &&
            cores[0]->userTickMask==LongCpu::liveTickMask;
        const bool turns=vm.desktopTurns && vm.translateBlocks && count==2;
#if defined(__aarch64__)
        vm.turnCacheActive=turns && vm.fastTurns;
        if(vm.turnCacheActive){
            publishCodePages();
        }else ++vm.codeWindow; // no rotating proofs may span parallel execution
#endif
        using Clock=std::chrono::steady_clock;
        while (budget && !vm.stopped) {
            vm.clocks();
            for(unsigned i=1;i<count;i++)
                if(state[i]==3)start(i);
            u64 elapsed=0;
            unsigned used=0;
            std::array<unsigned,maxCores> active{};
            unsigned n=0;
            u64 deadline=vm.nextTick;
            if(vm.cmos[11]&64)
                deadline=std::min<u64>(deadline,(vm.ticks|0x3fffu)+1);
            // A one-instruction budget must not retire one instruction on
            // *each* core. Do not consume interrupts for a deferred core.
            const unsigned first=budget<count?nextSmallSlice:0;
            for(unsigned j=0;j<count;++j) {
                unsigned i=first+j;
                if(i>=count)i-=count;
                if(state[i]!=2) continue;
                prepare(i);
                LongCpu& c=*cores[i];
                if(local[i].enabled && !(local[i].lvt[0]&65536))
                    deadline=std::min(deadline,local[i].deadline);
                if(c.asleep && c.delivery<0) continue;
                active[n++]=i;
                if(n==budget){
                    nextSmallSlice=i+1==count?0:i+1;
                    break;
                }
            }
            if(n) selected=active[0];
            // Keep compute-heavy cores running between device deadlines.
            // The fastest guest clock determines the safe upper bound.
            // Only amortize a rendezvous if the caller and all timers
            // permit it. Never enlarge a host input or display budget.
            unsigned limit=vm.translateBlocks?(n>1?131072u:32768u):8192u;
            // In the two-vCPU experiment, reuse short sequential slices.
            // Workers are parked between run() calls. Bound each quantum
            // when both cores are runnable so a spin lock can make progress.
            if(turns && n>1)limit=4096;
            unsigned slice=std::min(budget/std::max(1u,n),limit);
#ifdef LAYER_PROFILE
            const unsigned requested=slice;
#endif
            if(deadline<=vm.ticks)slice=1;
            if(n && deadline>vm.ticks && deadline-vm.ticks<slice){
                u64 remaining=slice;
                for(unsigned i=0;i<n;++i){
                    auto& c=*cores[active[i]];
                    remaining=std::min(remaining,(deadline-vm.ticks)*(c.tickMask+1)
                                -(c.retired&c.tickMask));
                }
                slice=unsigned(remaining);
            }
            // Timer boundaries and the tail of an input batch can leave only
            // a few hundred instructions per runnable vCPU. On ARM phones a
            // worker round trip can cost more than the entire remaining slice.
            // Run these short slices consecutively while all lanes are parked.
            // Preserve each CPU's budget, interrupt and clock. A preceding
            // CPU can send INIT to a sibling before it takes its turn.
            const bool small = n>1 && vm.translateBlocks && (turns || slice<=1024);
            interrupted=false;
            extended=slice>32768;
            const auto begin=pace && n ? Clock::now() : Clock::time_point{};
#ifdef LAYER_PROFILE
            auto& stats=vm.dispatchStats;
            const bool concurrent=n>1 && !small;
            if(n){
                ++stats.rounds;
                stats.parallel+=concurrent;
                stats.small+=small;
                stats.extended+=extended;
                stats.limited+=n>1 && budget/n<=32768;
                stats.clipped+=slice<requested;
                stats.lanes+=n;
                stats.offered+=u64(slice)*n;
            }
            const auto startNs=concurrent?profile::now():0;
#endif
            if(small){
                for(unsigned i=0;i<n && !vm.stopped;++i){
                    const unsigned id=active[i];
                    if(state[id]==2)cores[id]->slice(std::max(1u,slice));
                }
            }else{
                dispatch(active,n,std::max(1u,slice));
            }
#ifdef LAYER_PROFILE
            if(concurrent)stats.parallelNs+=profile::now()-startNs;
            stats.early+=interrupted;
#endif
            extended=false;
            for (unsigned i=0;i<n;i++) {
                auto& c=*cores[active[i]];
                used+=c.completed;
                elapsed=std::max(elapsed,c.currentTick-vm.ticks);
            }
            if(n>1 && !small)parallelSteps+=used;
#ifdef LAYER_PROFILE
            if(concurrent)stats.parallelSteps+=used;
#endif
            accounted+=used;
            vm.steps+=used;
            if(pace && used && elapsed && deadline>vm.ticks && !interrupted && !vm.stopped){
                // An APIC write or PIT reprogramming may have introduced
                // an earlier deadline during the slice. Never skip it.
                deadline=std::min(deadline,vm.nextTick);
                for(unsigned id=0;id<count;++id)
                    if(state[id]==2 && local[id].enabled && !(local[id].lvt[0]&65536))
                        deadline=std::min(deadline,local[id].deadline);
                if(vm.cmos[11]&64)deadline=std::min<u64>(deadline,(vm.ticks|0x3fffu)+1);
                auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-begin).count();
                if(deadline>vm.ticks && ns>0){
                    u64 advance=interactiveAdvance(elapsed,u64(ns),deadline-vm.ticks,vm.desktopBoost);
#ifdef LAYER_PROFILE
                    stats.extraTicks+=advance-elapsed;
#endif
                    elapsed=advance;
                }
            }
            vm.ticks+=elapsed;
            budget-=std::min(budget,used);
            if(!used && (++jumps>128 || !idle())){
                vm.halted=true;
                break;
            }
        }
    }catch(const std::exception& e) {
        vm.error=e.what();vm.stopped=true;
    }
    vm.turnCacheActive=false;
}
} // namespace layer

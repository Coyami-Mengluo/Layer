#include "whp.h"
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhvplatform.h>
#include <atomic>
#include <sstream>
#include <thread>

namespace layer {
namespace {
using Clock=std::chrono::steady_clock;
using Value=WHV_REGISTER_VALUE;
using Name=WHV_REGISTER_NAME;
using Exit=WHV_RUN_VP_EXIT_CONTEXT;
void verify(HRESULT result,const char* operation){
    if(FAILED(result)){
        std::ostringstream e;
        e<<operation<<" failed (0x"<<std::hex<<u32(result)<<")";
        throw Error(e.str());
    }
}
u64 widthMask(unsigned bytes){
    return bytes>=8 ? UINT64_MAX : (1ULL<<(8*bytes))-1;
}
void require(bool ok,const char* message){
    if(!ok)throw Error(message);
}
} // namespace

struct WinCpu::State {
    Machine& vm;
    WHV_PARTITION_HANDLE partition=nullptr;
    bool created=false,window=false,asleep=false;
    std::atomic<bool> active=false,done=false;
    std::thread timer;
    HANDLE idleTimer=nullptr;
    u64 pitStart=0;
    unsigned pitReload=65536;
    u8 pitLow=0;
    bool pitWriting=false,pitReading=false;
    Clock::time_point start;
    u64 exits=0,interrupts=0;

    explicit State(Machine& board):vm(board){}
    ~State(){
        done=true;
        if(timer.joinable())timer.join();
        if(idleTimer)CloseHandle(idleTimer);
        if(created)WHvDeleteVirtualProcessor(partition,0);
        if(partition)WHvDeletePartition(partition);
    }

    void initialize(){
        require(vm.linuxBoot && vm.longCpu && !vm.cluster && !vm.steps && !vm.ticks &&
                !vm.translateBlocks && (vm.virtioGpu || !vm.display.active()),
                "WHP requires a fresh single-core x86-64 Linux boot with serial or VirtIO graphics");
        BOOL present=false;
        UINT32 written=0;
        verify(WHvGetCapability(WHvCapabilityCodeHypervisorPresent,&present,sizeof(present),&written),
               "WHvGetCapability");
        require(present && written==sizeof(present),"Windows Hypervisor Platform is unavailable");
        verify(WHvCreatePartition(&partition),"WHvCreatePartition");
        UINT32 count=1;
        verify(WHvSetPartitionProperty(partition,WHvPartitionPropertyCodeProcessorCount,&count,
                                        sizeof(count)),"processor count");
        if(vm.bundled[0]){
            WHV_EXTENDED_VM_EXITS intercept{};
            intercept.X64CpuidExit=1;
            verify(WHvSetPartitionProperty(partition,WHvPartitionPropertyCodeExtendedVmExits,
                                           &intercept,sizeof(intercept)),"CPU feature profile");
            UINT32 selected[]={1,7};
            verify(WHvSetPartitionProperty(partition,WHvPartitionPropertyCodeCpuidExitList,
                                           selected,sizeof(selected)),"CPU feature queries");
        }
        verify(WHvSetupPartition(partition),"WHvSetupPartition");
        verify(WHvMapGpaRange(partition,vm.ram.data(),0,vm.ram.size(),
                WHvMapGpaRangeFlagRead|WHvMapGpaRangeFlagWrite|WHvMapGpaRangeFlagExecute),
               "WHvMapGpaRange");
        verify(WHvCreateVirtualProcessor(partition,0,0),"WHvCreateVirtualProcessor");
        created=true;
        constexpr Name names[]={
            WHvX64RegisterRip, WHvX64RegisterRsp, WHvX64RegisterRsi, WHvX64RegisterRflags,
            WHvX64RegisterCr0, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer,
            WHvX64RegisterGdtr, WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs,
            WHvX64RegisterEs, WHvX64RegisterFs, WHvX64RegisterGs
        };
        Value values[std::size(names)]{};
        values[0].Reg64=vm.ip+0x200;
        values[1].Reg64=vm.r[SP];
        values[2].Reg64=vm.r[SI];
        values[3].Reg64=2;
        values[4].Reg64=0x80000011;
        values[5].Reg64=0x1000;
        values[6].Reg64=0x20;
        values[7].Reg64=0x500;
        values[8].Table.Base=vm.gdtr.address;
        values[8].Table.Limit=vm.gdtr.limit;
        for(size_t i=9;i<std::size(names);++i){
            auto& seg=values[i].Segment;
            seg.Base=0;
            seg.Selector=i==9?0x10:0x18;
            seg.Limit=0xffffffff;
            seg.Attributes=i==9?0xa09b:0xc093;
        }
        verify(WHvSetVirtualProcessorRegisters(partition,0,names,std::size(names),values),
               "Linux entry registers");
        start=Clock::now();
        idleTimer=CreateWaitableTimerExW(nullptr,nullptr,2,TIMER_ALL_ACCESS);
        // Cancel only an outstanding run. Device mutation remains confined
        // to the caller. A guest with interrupts masked still yields.
        timer=std::thread([this]{
            auto wake=CreateWaitableTimerExW(nullptr,nullptr,2,TIMER_ALL_ACCESS);
            LARGE_INTEGER due{};
            due.QuadPart=-10000;
            while(!done){
                if(wake && SetWaitableTimer(wake,&due,0,nullptr,nullptr,FALSE))
                    WaitForSingleObject(wake,10);
                else std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if(active)WHvCancelRunVirtualProcessor(partition,0,0);
            }
            if(wake)CloseHandle(wake);
        });
    }

    u64 get(Name name)const{
        Value v{};
        verify(WHvGetVirtualProcessorRegisters(partition,0,&name,1,&v),"read register");
        return v.Reg64;
    }
    void set(Name name,u64 bits){
        Value v{};
        v.Reg64=bits;
        verify(WHvSetVirtualProcessorRegisters(partition,0,&name,1,&v),"set register");
    }
    void advance(const Exit& e,unsigned length){
        require(length && length<=15,"invalid x86 instruction length");
        set(WHvX64RegisterRip,e.VpContext.Rip+length);
    }
    // The emulator's PIC owns pending/service state. Ask WHP for the next
    // architectural interrupt window before acknowledging a device.
    void clock(){
        auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start);
        u64 us=u64(elapsed.count());
        vm.ticks=(us/1000000)*19090912+(us%1000000)*19090912/1000000;
        vm.clocks();
        if(!window && vm.master.take(false)>=0){
            Value notify{};
            notify.DeliverabilityNotifications.InterruptNotification=1;
            set(WHvRegisterDeliverabilityNotifications,notify.Reg64);
            window=true;
            asleep=false;
        }
    }
    void inject(){
        window=false;
        set(WHvRegisterDeliverabilityNotifications,0);
        int irq=vm.master.take(true);
        if(irq<0)return;
        int vector=vm.master.base+irq;
        if(irq==2){
            int slave=vm.slave.take(true);
            vector=vm.slave.base+(slave<0?7:slave);
        }
        Value v{};
        v.PendingInterruption.InterruptionPending=1;
        v.PendingInterruption.InterruptionType=WHvX64PendingInterrupt;
        v.PendingInterruption.InterruptionVector=u8(vector);
        set(WHvRegisterPendingInterruption,v.Reg64);
        asleep=false;
        ++interrupts;
    }
    void features(const Exit& e){
        const auto& c=e.CpuidAccess;
        u32 a=u32(c.DefaultResultRax),b=u32(c.DefaultResultRbx);
        u32 d=u32(c.DefaultResultRdx),x=u32(c.DefaultResultRcx);
        // Match the portable CPU's baseline for the OpenHarmony image's
        // userspace shader compiler. Keep the kernel's full XSAVE support.
        if(vm.bundled[0] && e.VpContext.ExecutionState.Cpl==3){
            if(u32(c.Rax)==1)x&=(1u<<26)|(1u<<27);
            if(u32(c.Rax)==7)a=b=d=x=0;
        }
        set(WHvX64RegisterRax,a);set(WHvX64RegisterRbx,b);
        set(WHvX64RegisterRcx,x);set(WHvX64RegisterRdx,d);
        advance(e,e.VpContext.InstructionLength);
    }
    void port(const Exit& e){
        auto& io=e.IoPortAccess;
        unsigned n=io.AccessInfo.AccessSize;
        require(!io.AccessInfo.StringOp && (n==1 || n==2 || n==4),"unsupported port access");
        if(io.AccessInfo.IsWrite){
            u32 value=u32(io.Rax&widthMask(n));
            // TSC calibration uses PIT channel 2 in mode 0. Its counter
            // starts after the high byte, independently of channel 0.
            if(io.PortNumber==0x42 && n==1){
                if(pitWriting){
                    pitReload=(value<<8)|pitLow;
                    if(!pitReload)pitReload=65536;
                    pitStart=vm.ticks;
                }else pitLow=u8(value);
                pitWriting=!pitWriting;
            }else{
                if(io.PortNumber==0x43 && (value&0xf0)==0xb0)
                    pitWriting=pitReading=false;
                if(io.PortNumber==0x61 && (value&1) && !(vm.port61&1))
                    pitStart=vm.ticks;
                vm.output(io.PortNumber,value,int(n));
            }
        }else{
            u64 value=vm.input(io.PortNumber,int(n))&widthMask(n);
            auto pit=(vm.ticks-pitStart)/16;
            if(io.PortNumber==0x42 && n==1){
                value=u8((pitReload-pit)>>(pitReading?8:0));
                pitReading=!pitReading;
            }
            if(io.PortNumber==0x61 && n==1)
                value=(value&~32u)|(pit>=pitReload?32:0);
            set(WHvX64RegisterRax,value|(n==4?0:io.Rax&~widthMask(n)));
        }
        advance(e,e.VpContext.InstructionLength);
    }

    // Device drivers use register MOV, MOVZX and immediate MOV for PCI
    // registers. The processor supplies the faulting physical address. Decode
    // just the size, register and instruction length, never a host pointer.
    void memory(const Exit& e){
        auto& m=e.MemoryAccess;
        require(m.AccessInfo.AccessType!=WHvMemoryAccessExecute && m.Gpa<=UINT32_MAX &&
                m.Gpa>=vm.ram.size(),"unexpected memory access outside RAM");
        unsigned p=0;
        auto next=[&](){
            require(p<m.InstructionByteCount && p<15,"truncated MMIO instruction");
            return unsigned(m.InstructionBytes[p++]);
        };
        bool word=false;
        unsigned rex=0,op=next();
        while(true){
            if(op==0x66)word=true;
            else if(op>=0x40 && op<=0x4f && e.VpContext.Cs.Long)rex=op;
            else if(op!=0x67 && op!=0x2e && op!=0x3e && op!=0x64 && op!=0x65)break;
            op=next();
        }
        bool extend=op==15;
        if(extend)op=next();
        bool test=!extend && (op==0xf6 || op==0xf7);
        bool imm=!extend && (op==0xc6 || op==0xc7);
        bool write=imm || (!extend && (op==0x88 || op==0x89));
        require((extend?(op==0xb6 || op==0xb7):(write || test || op==0x8a || op==0x8b)) &&
            write==(m.AccessInfo.AccessType==WHvMemoryAccessWrite),"unsupported MMIO instruction");
        unsigned dest=(rex&8)?8:word?2:4;
        unsigned width=extend?(op==0xb6?1:2):(op&1)?dest:1;
        if(!extend)dest=width;
        unsigned modrm=next(),mod=modrm>>6,rm=modrm&7;
        require(mod!=3 && m.Gpa+width<=UINT64_C(0x100000000),"bad MMIO operand");
        if(rm==4)rm=next()&7;
        unsigned skip=mod==1?1:mod==2 || rm==5?4:0;
        for(unsigned i=0;i<skip;++i)next();
        unsigned reg=((modrm>>3)&7)+((rex&4)?8:0);
        unsigned shift=(!rex && dest==1 && reg>=4)?8:0;
        if(shift)reg-=4;
        auto name=Name(unsigned(WHvX64RegisterRax)+reg);
        u64 data=0;
        if(imm || test){
            require(!(modrm&56),"invalid immediate");
            for(unsigned i=0;i<std::min(width,4u);++i)data|=u64(next())<<(8*i);
            if(width==8)data=u64(i64(i32(data)));
        }
        if(test){
            data&=vm.ioRead(u32(m.Gpa),int(width))&widthMask(width);
            u64 flags=e.VpContext.Rflags & ~u64(mathFlags);
            if(!data)flags|=ZF;
            if(data>>(8*width-1))flags|=SF;
            if(!(std::popcount(u8(data))&1))flags|=PF;
            set(WHvX64RegisterRflags,flags);
        }else if(write){
            if(!imm)data=get(name)>>shift;
            vm.ioWrite(u32(m.Gpa),int(width),data&widthMask(width));
        }else{
            data=vm.ioRead(u32(m.Gpa),int(width))&widthMask(width);
            if(dest<4)data=(get(name)&~(widthMask(dest)<<shift))|(data<<shift);
            set(name,data);
        }
        advance(e,p);
    }
    void run(Clock::time_point end){
        while(!vm.stopped && Clock::now()<end){
            clock();
            if(asleep){
                auto delay=vm.nextTick>vm.ticks?std::min(vm.nextTick-vm.ticks,Machine::normalIdle):1;
                LARGE_INTEGER due{};
                due.QuadPart=-LONGLONG(std::max<u64>(1,delay*10000000/19090912));
                if(idleTimer && SetWaitableTimer(idleTimer,&due,0,nullptr,nullptr,FALSE))
                    WaitForSingleObject(idleTimer,10);
                else std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            Exit event{};
            active=true;
            HRESULT hr=WHvRunVirtualProcessor(partition,0,&event,sizeof(event));
            active=false;
            verify(hr,"WHvRunVirtualProcessor");
            ++exits;
            try{
                switch(event.ExitReason){
                    case WHvRunVpExitReasonX64IoPortAccess:port(event);break;
                    case WHvRunVpExitReasonX64Cpuid:features(event);break;
                    case WHvRunVpExitReasonMemoryAccess:memory(event);break;
                    case WHvRunVpExitReasonX64InterruptWindow:inject();break;
                    case WHvRunVpExitReasonCanceled:break;
                    case WHvRunVpExitReasonX64Halt:
                        if(!(event.VpContext.Rflags&IF)){vm.halted=true;return;}
                        asleep=!window;
                        break;
                    default:throw Error("unhandled WHP exit");
                }
            }catch(const Error& x){
                std::ostringstream s;
                s<<x.what()<<" exit="<<unsigned(event.ExitReason)<<" rip=0x"<<std::hex<<event.VpContext.Rip;
                if(event.ExitReason==WHvRunVpExitReasonMemoryAccess){
                    auto& m=event.MemoryAccess;
                    s<<" gpa=0x"<<m.Gpa<<" bytes=";
                    for(unsigned j=0;j<std::min(15u,unsigned(m.InstructionByteCount));++j)
                        s<<unsigned(m.InstructionBytes[j])<<" ";
                }
                throw Error(s.str());
            }
        }
    }
};

WinCpu::WinCpu(Machine& vm):state(std::make_unique<State>(vm)){state->initialize();}
WinCpu::~WinCpu()=default;
std::string WinCpu::timerArgument(){
    UINT64 hz=0;
    UINT32 size=0;
    if(SUCCEEDED(WHvGetCapability(WHvCapabilityCodeProcessorClockFrequency,&hz,sizeof(hz),&size)) &&
       size==sizeof(hz) && hz>=1000000 && hz<=10000000000ULL)
        return "tsc_early_khz="+std::to_string((hz+500)/1000)+" ";
    return {};
}
void WinCpu::run(std::chrono::milliseconds duration){state->run(Clock::now()+duration);}
u64 WinCpu::exits()const{return state->exits;}
u64 WinCpu::interrupts()const{return state->interrupts;}
u64 WinCpu::position()const{return state->get(WHvX64RegisterRip);}
} // namespace layer

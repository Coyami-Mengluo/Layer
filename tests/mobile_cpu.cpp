// Use the *same* source on both revisions. Supply a synthetic direct64.bin
// or directSpeed.bin from tests/check.py, not an OS image. Its boot header
// sets up the real Machine/LongCpu/Cluster path; only guest RAM is changed.
#include "vm.h"
#include <chrono>
#include <iostream>

using namespace layer;
namespace {
constexpr u32 rounds=1u<<21, src=0x30000, other=src+(4u<<20), dst=0x41000;
struct Work {
    const char* name;
    unsigned cpus;
    Bytes body;
    u32 increment;
    unsigned copied=0;
};
void bench(Image& image,Disk& disk,const Boot& boot,const Work& work,bool jit){
    auto vm=std::make_unique<Machine>(64);
    vm->setCores(work.cpus);
    vm->translateBlocks=jit;
    vm->boot(image,disk,boot);
    // CLI; XOR EAX,EAX; MOV ECX,rounds; MOV ESI,src; MOV EDX,other; MOV EDI,dst
    Bytes code={0xfa,0x31,0xc0};
    auto mov=[&](u8 op,u32 value){
        code.push_back(op);
        for(unsigned i=0;i<4;++i)code.push_back(u8(value>>(8*i)));
    };
    mov(0xb9,rounds);mov(0xbe,src);mov(0xba,other);mov(0xbf,dst);
    auto loop=code.size();
    code.insert(code.end(),work.body.begin(),work.body.end());
    code.insert(code.end(),{0xff,0xc9,0x75}); // DEC ECX; JNZ loop
    code.push_back(u8(loop-code.size()-1));
    code.insert(code.end(),{0x89,0x47,64,0xf4}); // MOV [RDI+64],EAX; HLT
    auto* ram=vm->ram.data();
    std::copy(code.begin(),code.end(),ram+0x100200);
    put32(ram+src,7);put32(ram+other,11);
    if(work.copied){
        for(unsigned i=0;i<16;++i)ram[src+1+i]=u8(9+i*19);
        put32(ram+src+1,13);
    }
    auto start=std::chrono::steady_clock::now();
    while(!vm->stopped && !vm->halted && vm->steps<100000000)vm->run(250000);
    double s=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    auto stats=vm->translationStats();
    // The secondary is deliberately parked (no SIPI). tests/speed.cpp
    // separately exercises actual simultaneous execution on 2/4/8 CPUs.
    if(!vm->halted || vm->stopped || vm->online()!=1 || stats.unavailable ||
       le32(ram+dst+64)!=work.increment*rounds ||
       (work.copied && std::memcmp(ram+src+1,ram+dst+3,work.copied)))
        throw Error(std::string(work.name)+": "+vm->error+" "+vm->status());
    std::cout<<work.name<<" steps="<<vm->steps<<" seconds="<<s
             <<" MIPS="<<(vm->steps/s/1e6)<<" translated="<<stats.instructions
             <<" partial="<<stats.misses<<" checksum=OK\n";
}
}
int main(int argc,char** argv){
    if(argc<2 || argc>3 || (argc==3 && std::string(argv[2])!="--interpret")){
        std::cerr<<"usage: mobile_cpu direct64.bin [--interpret]\n";return 1;
    }
    try{
        Image img(argv[1]);
        Disk disk(img);
        auto boot=inspect(img);
        if(!boot.longKernel || boot.arm64)throw Error("expected direct x86-64 kernel fixture");
        const Work jobs[]={
            {"single-hot",1,{0x83,0xc0,3},3}, // ADD EAX,3
            {"single-three-block",1,{0xff,0xc0,0xeb,4,0x90,0x90,0x90,0x90,
                                      0x83,0xc0,2,0xeb,3,0x90,0x90,0x90},3},
            {"single-4MiB-alias",1,{0x8b,0x1e,0x03,0x02,0x01,0xd8},18},
            {"parked-packed32",2,{0x8b,0x5e,1,0x01,0xd8,0x89,0x5f,3},13,4},
            {"parked-movdqu",2,{0xf3,0x0f,0x6f,0x46,1,0xf3,0x0f,0x7f,0x47,3,
                                 0x83,0xc0,3},3,16},
        };
        for(const auto& job:jobs)bench(img,disk,boot,job,argc==2);
    }catch(const std::exception& e){
        std::cerr<<e.what()<<"\n";return 2;
    }
}

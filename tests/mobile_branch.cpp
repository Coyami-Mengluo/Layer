// ARM64 phone probe. Both guests run the same twelve x86 instructions per
// iteration with identical target addresses. Neither guest touches shared RAM.
// Exercise both trace encodings and a displacement outside the trace window.
#include "vm.h"
#include <chrono>
#include <iostream>

using namespace layer;
namespace {
constexpr unsigned rounds=1u<<22;

template<class Stats> u64 nativeLinks(const Stats& stats){
    if constexpr(requires{stats.nativeLinks;})return stats.nativeLinks;
    return 0;
}

u32 expected(){
    u32 x=1234;
    for(unsigned i=0;i<rounds;i++){
        x^=x<<13;
        x^=x>>17;
        x^=x<<5;
    }
    return x;
}

void run(Image& image,Disk& disk,const Boot& profile,unsigned form,u32 reference){
    Machine vm(64);
    vm.translateBlocks=true;
    vm.boot(image,disk,profile);
    Bytes code{0xfa,0xb8,0xd2,4,0,0,0xb9,0,0,0,0};
    put32(code.data()+7,rounds);
    const auto loop=code.size();
    // MOV EDX,EAX / SHL EDX,13 / XOR EAX,EDX / MOV EDX,EAX / SHR EDX,17
    code.insert(code.end(),{0x89,0xc2,0xc1,0xe2,13,0x31,0xd0,0x89,0xc2,0xc1,0xea,17});
    const u8 gap=form==2?40:4;
    if(form==1)code.insert(code.end(),{0xeb,7,0x90,0x90,0x90});
    else code.insert(code.end(),{0xe9,gap,0,0,0});
    code.insert(code.end(),gap,0x90);
    // XOR EAX,EDX / MOV EDX,EAX / SHL EDX,5 / XOR EAX,EDX / DEC ECX / JNZ
    code.insert(code.end(),{0x31,0xd0,0x89,0xc2,0xc1,0xe2,5,0x31,0xd0,0xff,0xc9,0x75});
    code.push_back(u8(loop-code.size()-1));
    code.insert(code.end(),{0x89,4,0x25,0,0,4,0,0xf4});
    std::copy(code.begin(),code.end(),vm.ram.data()+0x100200);
    auto start=std::chrono::steady_clock::now();
    while(!vm.halted && !vm.stopped && vm.steps<13u*rounds)vm.run(250000);
    double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
    auto stats=vm.translationStats();
    if(!vm.halted || vm.stopped || stats.unavailable || stats.instructions<11u*rounds ||
       le32(vm.ram.data()+0x40000)!=reference || vm.steps!=12u*rounds+5)
        throw Error("branch probe failed: "+vm.error+" "+vm.status());
    std::cout<<(form==2?"separate":form?"rel8":"rel32")<<" steps="<<vm.steps
             <<" linked="<<stats.linked<<" native="<<nativeLinks(stats)
             <<" MIPS="<<vm.steps/seconds/1e6<<" checksum="<<reference<<std::endl;
}
}

int main(int argc,char** argv){
    if(argc!=2)return 1;
    try{
        Image image(argv[1]);
        Disk disk(image);
        auto profile=inspect(image);
        if(!profile.longKernel || profile.arm64)throw Error("expected direct64.bin");
        auto reference=expected();
        for(int i=0;i<3;++i)
            for(unsigned form:{0,1,2,2,1,0})run(image,disk,profile,form,reference);
    }catch(const std::exception& e){
        std::cerr<<e.what()<<"\n";
        return 2;
    }
}

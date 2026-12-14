// Run the same eight checked workloads regardless of topology.
#include "vm.h"
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>

using namespace layer;
static u32 expected(unsigned i){
    std::array<u32,513> buffer{};
    u32 x=i+1234;
    for(unsigned left=2097152;left;--left){
        x^=x<<13;
        x^=x>>17;
        x^=x<<5;
        unsigned slot=left&511;
        buffer[slot]=x;
        x+=buffer[slot+1];
    }
    return x;
}
int main(int argc,char** argv) {
    if(argc<2)return 1;
    Image img(argv[1]);
    Disk disk(img);
    auto b=inspect(img);
    std::array<u32,8> reference{};
    for(unsigned i=0;i<reference.size();++i)reference[i]=expected(i);
    for(unsigned cpus:{1u,2u,4u,8u}){
        Machine vm(64);
        vm.translateBlocks=argc<3 || std::string(argv[2])!="--interpret";
        vm.setCores(cpus);
        vm.boot(img,disk,b);
        auto start=std::chrono::steady_clock::now();
        while(!(vm.stopped || vm.halted) && vm.steps<260000000)vm.run(250000);
        auto time=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        if(!vm.halted || vm.stopped || vm.online()!=cpus){
            std::cerr<<vm.error<<" "<<vm.status()<<"\n";return 2;
        }
        for(unsigned i=0;i<reference.size();++i){
            u32 value=le32(vm.ram.data()+0x41000+8192*i);
            if(value!=reference[i]){
                std::cerr<<"Mismatch on "<<i<<": "<<value<<" != "<<reference[i]<<"\n";return 3;
            }
        }
        auto stats=vm.translationStats();
        std::cout<<cpus<<" vCPU, "<<vm.steps<<" instructions ("<<stats.instructions<<" translated, "
                 <<stats.compiled<<" blocks, "<<stats.misses<<" partial), "<<time<<" s, "
                 <<vm.steps/time/1e6<<" MIPS, 8 checksums OK"<<std::endl;
    }
}

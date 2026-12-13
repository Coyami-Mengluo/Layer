#include "vm.h"
#include <chrono>
#include <iostream>
#include <sstream>
using namespace layer;
int main(int argc,char** argv){
    try{
        if(argc<2){std::cerr<<"layer-run IMAGE [--ram MiB] [--steps N] [--cmd TEXT] [--trace N] [--keys TEXT] [--initrd FILE] [--delta FILE] [--blank FILE] [--disk]\n";return 2;}
        u64 limit=50000000,trace=UINT64_MAX;unsigned mb=128;std::string keys,cmd,changes,blank,initrd;
        std::string upon,expect;bool typed=false;
        bool fromHard=false;
        for(int i=2;i<argc;i++){
            std::string opt=argv[i];
            if(opt=="--disk"){fromHard=true;continue;}
            if(++i>=argc)throw Error("missing value");
            if(opt=="--ram")mb=std::stoul(argv[i]);
            else if(opt=="--steps")limit=std::stoull(argv[i]);
            else if(opt=="--trace")trace=std::stoull(argv[i]);
            else if(opt=="--keys")keys=argv[i];
            else if(opt=="--upon")upon=argv[i];
            else if(opt=="--expect")expect=argv[i];
            else if(opt=="--cmd")cmd=argv[i];
            else if(opt=="--delta")changes=argv[i];
            else if(opt=="--blank")blank=argv[i];
            else if(opt=="--initrd")initrd=argv[i];
            else throw Error("unknown option");
        }
        Image image(argv[1]);Boot b=inspect(image);
        std::cerr<<b.format<<" "<<b.detail<<"\n";
        if(!b.bootable())return 2;
        Disk disk(image,changes);
        std::unique_ptr<Image> target,rd;std::unique_ptr<Disk> writable;
        if(!blank.empty()){target=std::make_unique<Image>(blank);writable=std::make_unique<Disk>(*target,blank+".delta");}
        if(!initrd.empty())rd=std::make_unique<Image>(initrd);
        Machine vm(mb);vm.boot(image,disk,b,writable.get(),fromHard,cmd,rd.get());
        if(!keys.empty()&&upon.empty())vm.type(keys);
        auto t=std::chrono::steady_clock::now();
        u64 last=0;size_t sent=0;
        while(!vm.stopped&&!vm.waiting&&vm.steps<limit){
            vm.setDebug(vm.steps>=trace);
            u64 stop=vm.steps<trace?std::min(trace,limit):limit;
            vm.run(unsigned(std::min<u64>(250000,stop-vm.steps)));
            if(vm.serial.size()>sent){
                std::cout<<vm.serial.substr(sent)<<std::flush;sent=vm.serial.size();
            }
            if(!typed&&!upon.empty()&&vm.serial.find(upon)!=std::string::npos){
                vm.type(keys);typed=true;
            }
            if(!expect.empty()&&vm.serial.find(expect)!=std::string::npos)break;
            if(vm.steps==last&&vm.halted)break;
            last=vm.steps;
        }
        if(!vm.linuxBoot)std::cout<<"\n"<<vm.screen();
        std::cerr<<(vm.waiting?"INPUT":vm.stopped?"STOP":vm.halted?"HALT":"LIMIT")
                 <<" steps="<<vm.steps<<" time="<<std::chrono::duration<double>(std::chrono::steady_clock::now()-t).count()<<"s "
                 <<vm.error<<"\n"<<vm.status()<<"\n";
        return vm.error.empty()&&(expect.empty()||vm.serial.find(expect)!=std::string::npos)?0:1;
    }catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 2;}
}

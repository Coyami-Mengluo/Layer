// End-to-end, from a virtio tablet press to a visible change in the guest scanout.
// The surrounding Python test verifies the specific Ubuntu Live ISO and uses a
// fresh working directory. No host mouse, installed guest agent or saved VM.
#include "vm.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace layer;
namespace {
using Clock = std::chrono::steady_clock;
constexpr unsigned width = 800, height = 600;
constexpr u64 million = 1000000, second = 19090912; // guest PIT units
struct View {
    unsigned white = 0, purple = 0, red = 0, tileWhite = 0;
    explicit View(const u8* pixels) {
        auto bright = [](const u8* p) {return p[0]>224 && p[1]>224 && p[2]>224;};
        for(unsigned y=60;y<560;y+=9) for(unsigned x=90;x<720;x+=11) {
            auto p = pixels+4*(y*width+x);
            white += bright(p);
            purple += p[2]>p[1]+28 && p[0]>p[1]+15;
        }
        // Only observe the selectable upper-left tile. The timer also
        // repaints when the player has not actually selected anything.
        for(unsigned y=99;y<=165;++y) for(unsigned x=152;x<=204;++x) {
            auto p = pixels+4*(y*width+x);
            red += p[2]>222 && p[1]<75 && p[0]<75;
            tileWhite += bright(p);
        }
    }
    bool desktop() const {return white<200 && purple>1800;}
    bool calendar() const {return white>1800 && purple<1200;}
    bool board() const {return white>=750 && purple<450 && tileWhite>900;}
};

struct Session {
    Machine& vm;
    Clock::time_point start = Clock::now();
    u64 progress = 0;
    bool pressed = false;
    int pressIndex = -1;
    u64 lastTicks=0;
    double progressTime=0;
    int x = 0, y = 0;
    u64 down = 0;
    double downTime = 0, hostHold = -1, guestHold = -1;
    std::string serial;
    int login = 0;
    unsigned misses = 0;

    explicit Session(Machine& vm) : vm(vm) {}
    double now() const {return std::chrono::duration<double>(Clock::now()-start).count();}
    void snapshot(const std::string& name) {
        auto p = vm.display.bytes();
        std::ofstream file(name+".ppm",std::ios::binary);
        file<<"P6\n"<<width<<" "<<height<<"\n255\n";
        Bytes rgb(3*width*height);
        for(unsigned i=0;i<width*height;++i)
            for(unsigned j=0;j<3;++j) rgb[3*i+j]=p[4*i+2-j];
        file.write(reinterpret_cast<const char*>(rgb.data()),rgb.size());
        if(!file) throw std::runtime_error("Cannot save scanout");
    }
    void pump() {
        auto before = vm.steps;
        vm.idleTicks = 0;
        vm.run(vm.cooperative ? 97500 : 250000);
        if(!vm.error.empty()) throw std::runtime_error(vm.error);
        if(vm.stopped || vm.waiting || (before==vm.steps && vm.halted && !vm.idleTicks)
           || vm.steps>220000*million || now()>5400)
            throw std::runtime_error("Guest stopped or exceeded test budget");
        // Use the same short-tap bounds as GuestInput on Android.
        if(pressed){
            auto ticks=vm.ticks-down;
            double dt=now()-downTime;
            if(vm.ticks>lastTicks){lastTicks=vm.ticks;progressTime=now();}
            bool extend=ticks>=second/1000 && ticks<second/40 && dt<0.400 &&
                        now()-progressTime<0.055;
            int index=vm.touchIndex();
            u16 posted=u16(index-pressIndex);
            bool recycled=pressIndex>=0 && index>=0 && posted>=4 && posted<=64;
            bool release=recycled ? ticks>=second/40 || dt>=0.145 || now()-progressTime>=0.045 ||
                                    (dt>=0.045 && ticks>=second*9/1000)
                                  : ticks>=second/25 || (dt>=0.055 && !extend);
            if(release){
                vm.contact(x,y,false);
                pressed=false;
                hostHold=dt*1000;
                guestHold=double(ticks)*1000/second;
            }
        }
        if(vm.steps>=progress) {
            std::cerr<<"progress steps="<<vm.steps<<" time="<<now()<<" frames="<<vm.gpu().frameCount()
                     <<" active="<<login<<"\n";
            progress=vm.steps+5000*million;
        }
        if(vm.serial.empty()) return;
        if(login<3) {
            serial+=vm.serial;
            if(!login && serial.find("ubuntu login:")!=std::string::npos) {
                vm.type("ubuntu\r"); login=1; serial.clear();
            } else if(login==1 && serial.find("ubuntu@ubuntu:~$ ")!=std::string::npos) {
                vm.type("gsettings set org.gnome.desktop.interface enable-animations false; "
                        "gsettings set org.gnome.desktop.session idle-delay 0; "
                        "until systemctl --user is-active -q graphical-session.target && "
                        "grep -q virtio_gpu_dri.so /proc/$(pgrep -x gnome-shell|head -1)/maps; "
                        "do sleep 3; done; echo LAYER_$(echo ACTIVE)\r");
                login=2; serial.clear();
            } else if(login==2 && serial.find("LAYER_ACTIVE")!=std::string::npos) {
                login=3; serial.clear();
            }
            if(serial.size()>65536) serial.erase(0,serial.size()-4096);
        }
        vm.serial.clear();
    }
    // Let the Live session finish starting services. Count actual vCPU
    // idle time, not wall time, since the runner advances guest timers.
    void settle(u64 minimum,u64 idle,u64 limit) {
        auto ticks=vm.ticks;
        u64 skipped=0;
        while(pressed || vm.ticks-ticks<minimum || (skipped<idle && vm.ticks-ticks<limit)) {
            pump();
            skipped+=vm.idleTicks;
        }
    }
    View view() {
        vm.display.clean();
        return View(vm.display.bytes());
    }
    template<class Check>
    bool tap(const char* name,int index,int a,int b,Check changed) {
        if(!vm.directTouch() || pressed || changed(view()))
            throw std::runtime_error(std::string("Unexpected initial state for ")+name);
        auto steps=vm.steps, frames=vm.gpu().frameCount();
        auto begin=now();
        lastTicks=down=vm.ticks;
        progressTime=downTime=begin;
        hostHold=guestHold=-1;
        pressIndex=vm.touchIndex();
        vm.contact(x=a,y=b,true);
        pressed=true;
        while(vm.ticks-down<second*15 && vm.steps-steps<6000*million) {
            pump();
            if(!vm.display.dirty() || !changed(view())) continue;
            double elapsed=now()-begin;
            std::cout<<name<<" n="<<index<<" ms="<<elapsed*1000<<" steps="<<vm.steps-steps
                     <<" frames="<<vm.gpu().frameCount()-frames<<" hold_ms="<<hostHold
                     <<" guest_hold_ms="<<guestHold<<std::endl;
            if(index==1) snapshot(name);
            settle(second*2/5,0,0);
            return true;
        }
        std::cerr<<"MISS action="<<name<<" n="<<index<<" ms="<<(now()-begin)*1000
                 <<" steps="<<vm.steps-steps<<" frames="<<vm.gpu().frameCount()-frames
                 <<" hold_ms="<<hostHold<<" guest_hold_ms="<<guestHold<<"\n";
        if(!misses++)snapshot("timeout");
        return false;
    }
    void exercise() {
        do {pump();} while(login!=3 || !view().desktop());
        std::cout<<"wallpaper seconds="<<now()<<" steps="<<vm.steps<<std::endl;
        vm.cooperative=true;
        settle(second*8,second*2,second*35);
        if(!view().desktop()) throw std::runtime_error("Desktop did not settle");
        snapshot("wallpaper");
        for(int i=1;i<=7;++i) {
            if(!tap("calendar",i,1091,39,[](View v){return v.calendar();})){
                if(view().desktop())continue;
                throw std::runtime_error("Unrecognized desktop after tap");
            }
            if(!tap("dismiss",i,1600,1904,[](View v){return v.desktop();}))
                throw std::runtime_error("Calendar remained open");
        }
        auto begin=now();
        auto steps=vm.steps;
        vm.type("systemd-run --user --no-block /usr/games/gnome-mahjongg\r");
        do {
            pump();
            if(vm.steps-steps>16000*million) throw std::runtime_error("Board missing");
        } while(!vm.display.dirty() || !view().board());
        std::cout<<"board ms="<<(now()-begin)*1000<<" steps="<<vm.steps-steps<<std::endl;
        settle(second*3,second,second*15);
        auto v=view();
        if(!v.board() || v.red>=50) throw std::runtime_error("Unexpected initial selection");
        snapshot("board");
        for(int i=1;i<=12;++i){
            bool select=view().red<50;
            tap("tile",i,182*2047/799,133*2047/599,[select](View v){
                return v.board() && (select ? v.red>=300 : v.red<50);
            });
        }
        auto* gpu=vm.gpu().renderer();
        if(!gpu || !gpu->stats().draws || gpu->stats().errors || vm.gpu().errors())
            throw std::runtime_error("3D not active or failed");
        if(misses)throw std::runtime_error("Missing visual responses: "+std::to_string(misses));
        std::cout<<"PASS draws="<<gpu->stats().draws<<" readbacks="<<gpu->stats().readbacks
                 <<" frames="<<vm.gpu().frameCount()<<" seconds="<<now()<<std::endl;
    }
};
}

int main(int argc,char** argv) {
    try {
        if(argc!=3) return 1;
        Image image(argv[1]);
        auto menu=scan(image);
        auto boot=menu.select();
        if(!boot.bootable() || !boot.linuxImage.bytes) return 1;
        Disk disk(image,"");
        Machine vm(2048);
        vm.translateBlocks=true;
        vm.setCores(2);
        vm.virtioGpu=vm.graphics3D=vm.screenFirst=true;
        vm.display.configure(width,height);
        vm.boot(image,disk,boot,nullptr,false,argv[2]);
        Session(vm).exercise();
        return 0;
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<"\n";
        return 2;
    }
}

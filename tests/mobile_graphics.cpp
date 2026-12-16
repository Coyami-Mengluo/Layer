// On an authorized ARM64 phone: tests/android_bench.py --serial SERIAL --probes
// Or run in the checkout root on Linux with EGL/GLES 3:
//   c++ -std=c++20 -O2 -pthread -Iengine engine/{gles,gpu,gpu_pci,shader,scene,scene_draw,scene_memory,scene_commands}.cpp tests/mobile_graphics.cpp -ldl -o build/gfx-probe
//   python3 -Bc 'from guest.tiles import scene; import sys; sys.stdout.buffer.write(scene())' | EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1 build/gfx-probe
// The unchanged probe also builds against the 0.8.2 engine. Compare like
// drivers and build flags, without LAYER_GL_TRACE. This does not measure FPS.
#include "pipeline.h"
#include "gpu.h"
#include "display.h"
#include <chrono>
#include <cstdio>
#include <iostream>
#include <algorithm>
using namespace layer;
using namespace layer::gfx;

// android_bench also builds this file with the baseline engine headers.
template<class Gpu> static void finishRing(Gpu& gpu,Bytes& ram){
    if constexpr(requires{gpu.poll(ram,true);})gpu.poll(ram,true);
}

// Measure the queue handoff, not rasterization. Each SUBMIT contains one
// NOP. Reuse the same descriptors; the used index wraps during the run.
static void ring(){
    Display d;
    d.configure(640,480);
    VirtGpu gpu;
    gpu.attach(d,true);
    Bytes ram(16384);
    auto wr=[&](u32 a,int width,u64 v){gpu.store(0xd2000000+a,width,v,ram);};
    constexpr u32 desc=0,avail=2048,used=2560,cmd=4096,resp=8192;
    wr(12,4,1);wr(8,4,1);wr(12,4,1);
    wr(24,2,64);wr(32,8,desc);wr(40,8,avail);wr(48,8,used);wr(28,2,1);wr(20,1,12);
    for(u32 i=0;i<64;++i)put16(ram.data()+avail+4+2*i,(i%32)*2);
    for(u32 i=0;i<32;++i){
        auto* q=ram.data()+desc+32*i;
        put64(q,cmd+i*64);put32(q+8,36);put16(q+12,1);put16(q+14,2*i+1);
        put64(q+16,resp+i*64);put32(q+24,24);put16(q+28,2);
        auto* p=ram.data()+cmd+i*64;
        put32(p,0x207);put32(p+16,1);put32(p+24,4);
    }
    auto* p=ram.data()+cmd;
    put32(p,0x200);put32(p+24,0);put16(ram.data()+avail+2,1);wr(0x100,2,0);
    ensure(le32(ram.data()+resp)==0x1100,"context");
    put32(p,0x207);put32(p+24,4);
    u16 n=1;
    for(int size:{1,8,32}){
        std::array<double,7> times{};
        for(auto& t:times){
            constexpr int total=4096;
            auto start=std::chrono::steady_clock::now();
            for(int k=0;k<total;k+=size){
                n+=size;
                put16(ram.data()+avail+2,n);
                wr(0x100,2,0);
            }
            finishRing(gpu,ram); // Include completion and all used-ring writes.
            auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
            ensure(le16(ram.data()+used+2)==n && !gpu.errors() && gpu.renderer()->stats().batches==gpu.requests()-1,"queue");
            t=double(ns)/total/1000.;
        }
        std::sort(times.begin(),times.end());
        std::printf("ring=%2d median=%.3f us/request min=%.3f max=%.3f\n",size,times[3],times.front(),times.back());
    }
}

// Near the resource/object limits, compare a small working set with one
// much larger than the direct-mapped cache. Always consume both lookups.
static void handles(){
    Pipeline p;
    p.context(1,true);
    auto& ctx=p.contexts.at(1);
    auto& b=ctx.sessions.at(0);
    for(u32 i=1;i<=2048;++i){
        u32 params[]={i,0,64,0,32+i%7,1,1,1,0,0,0};
        p.create(reinterpret_cast<const u8*>(params));
        p.reference(1,i,true);
    }
    for(u32 i=1;i<=8192;++i){
        u32 words[]={i,i+7};
        p.setObject(ctx,b,2,words);
    }
    for(u32 size:{8,32,2048}){
        std::array<double,7> times{};
        u64 sum=0;
        for(auto& t:times){
            auto start=std::chrono::steady_clock::now();
            constexpr u32 rounds=1u<<20;
            for(u32 i=0;i<rounds;++i){
                auto key=1+((i*237)&(size-1));
                auto obj=1+((i*73)&(size-1))+2048;
                sum+=p.access(ctx,key).pixels.size()+b.lookup(2,obj).words[1];
            }
            auto dt=std::chrono::steady_clock::now()-start;
            t=double(std::chrono::duration_cast<std::chrono::nanoseconds>(dt).count())/rounds;
        }
        std::sort(times.begin(),times.end());
        std::printf("%u warm IDs: %.2f ns/pair (%.2f-%.2f), checksum=%llu\n",
                    size,times[3],times.front(),times.back(),(unsigned long long)sum);
    }
}

// Count driver calls on the real guest fixture after warming all caches.
static void graphics(const Bytes& bytes){
    Pipeline p;
    auto& gl=p.gl;
    std::printf("renderer=%s\n", gl.name.c_str());
    size_t i=0;
    std::span<const u8> frame;
    bool setup=true;
    while(i+4<=bytes.size()){
        auto size=le32(bytes.data()+i);
        i+=4;
        if(!size){setup=false;continue;}
        ensure(size>=32 && size<=bytes.size()-i,"packet");
        auto* r=bytes.data()+i;
        i+=size;
        u32 id=le32(r+16);
        if(!setup){frame={r+32,size-32}; break;}
        switch(le32(r)){
            case 0x200:p.context(id,true);break;
            case 0x202:p.reference(id,le32(r+24),true);break;
            case 0x204:ensure(size>=72,"short resource");p.create(r+24);break;
            case 0x207:p.submit(id,{r+32,size-32});break;
            case 0x103:break;
            default:throw Error("fixture");
        }
    }
    ensure(!frame.empty(),"empty scene");
    p.submit(1,frame);gl.Finish();
    static unsigned checks=0,binds=0,status=0,textures=0,pointers=0;
    static unsigned programs=0,units=0,fbos=0;
    static auto program=gl.UseProgram;
    static auto unit=gl.ActiveTexture;
    static auto fbo=gl.BindFramebuffer;
    gl.UseProgram=[](Id b){++programs;program(b);};
    gl.ActiveTexture=[](Id b){++units;unit(b);};
    gl.BindFramebuffer=[](Id t,Id b){++fbos;fbo(t,b);};
    static auto error=gl.GetError;
    static auto bind=gl.BindBuffer;
    static auto fb=gl.CheckFramebufferStatus;
    static auto tex=gl.BindTexture;
    static auto attrib=gl.VertexAttribPointer;
    gl.GetError=[](){++checks;return error();};
    gl.BindBuffer=[](Id t,Id b){++binds;bind(t,b);};
    gl.CheckFramebufferStatus=[](Id t){++status;return fb(t);};
    gl.BindTexture=[](Id t,Id b){++textures;tex(t,b);};
    gl.VertexAttribPointer=[](Id a,int b,Id c,u8 d,int e,const void* f){++pointers;attrib(a,b,c,d,e,f);};
    for(int n=0;n<100;++n)p.submit(1,frame);
    gl.Finish();
    ensure(p.stats.draws==101,"unexpected draw count");
    std::printf("100 warm indexed frames: checks=%u binds=%u fbStatus=%u textures=%u vertexAttrib=%u draws=100\n",
                checks,binds,status,textures,pointers);
    std::printf("programs=%u units=%u framebufferBinds=%u\n",programs,units,fbos);
    Bytes img(640*480*4);
    p.scan(1,img,0,0,640,480);
    u64 hash=14695981039346656037ULL;
    for(auto b:img){hash^=b;hash*=1099511628211ULL;}
    std::printf("frame FNV-1a=%016llx\n",(unsigned long long)hash);
    // A deferred GL error still belongs to this SUBMIT. In particular a
    // subsequent malformed command must not leak the error into the next one.
    Bytes broken(frame.begin(),frame.end());
    broken.insert(broken.end(),{0,0,1,0});
    for(auto packet:{frame,std::span<const u8>(broken)}){
        static bool inject=false;
        inject=true;
        gl.GetError=[](){
            if(inject){inject=false;return Id(0x502);}
            return error();
        };
        bool failed=false;
        try{p.submit(1,packet);}catch(const Error&){failed=true;}
        gl.GetError=error;
        ensure(failed && !inject,"lost GL error at submission boundary");
        p.submit(1,frame);
    }
    const u32 params[]={9,2,67,0,640,480,1,1,0,0,0};
    p.create(reinterpret_cast<const u8*>(params));p.reference(1,9,true);
    const u32 copy[]={9,0,0,0,0,1,0,0,0,0,32,24,1};
    auto& ctx=p.contexts.at(1);
    p.blit(ctx,copy,true);
    checks=binds=status=textures=pointers=0;
    fbos=0;
    for(int n=0;n<100;++n)p.blit(ctx,copy,true);
    gl.Finish();
    std::printf("100 warm blits: checks=%u fbStatus=%u textures=%u\n",checks,status,textures);
    auto before=p.stats.readbackBytes;
    Bytes dst(img.size());
    p.scan(9,dst,0,0,640,480);
    std::printf("framebufferBinds=%u patchReadback=%llu\n",fbos,
                (unsigned long long)(p.stats.readbackBytes-before));
    for(unsigned y=0;y<480;++y)for(unsigned x=0;x<640;++x){
        auto at=(y*640+x)*4;
        for(unsigned ch=0;ch<4;++ch)
            ensure(dst[at+ch]==(x<32 && y<24?img[at+ch]:0),"patch scanout");
    }
    std::array<double,9> times{};
    for(auto& t:times){
        auto start=std::chrono::steady_clock::now();
        for(int i=0;i<30;++i){
            p.blit(ctx,copy,true);
            p.scan(9,dst,0,0,640,480);
        }
        t=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count()/30;
    }
    std::sort(times.begin(),times.end());
    std::printf("32x24 blit + 640x480 scan median=%.1f us (%.1f-%.1f)\n",times[4],times.front(),times.back());
}

int main(){
    try{
        Bytes bytes(512u<<10);
        std::cin.read(reinterpret_cast<char*>(bytes.data()),bytes.size());
        ensure(std::cin.eof() && std::cin.gcount()>0,"expected the guest.tiles.scene fixture on stdin");
        bytes.resize(size_t(std::cin.gcount()));
        ring();
        handles();
        graphics(bytes);
    }catch(const std::exception& e){
        std::fprintf(stderr,"graphics probe: %s\n",e.what());
        return 1;
    }
}

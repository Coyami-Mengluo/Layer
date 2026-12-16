// ARM64 phone-only experiment. Compare isolated GL work for many small
// guest read/modify/upload operations between two draws. Does not estimate
// the cost of a VirtIO round trip or assume GNOME uses this exact sequence.
#include "pipeline.h"
#include <algorithm>
#include <chrono>
#include <cstdio>

using namespace layer;
using namespace layer::gfx;

namespace {
constexpr u32 width=730, height=573, w=28, h=15;
struct Sample {
    double us;
    u64 reads,bytes;
};

Sample run(Pipeline& p, unsigned n, unsigned prefetch) {
    auto& src=p.find(1);
    auto& dst=p.find(2);
    auto& ctx=p.contexts.at(1);
    Bytes expected=src.pixels, patch(w*h*4);
    Segment segment{0,u32(patch.size())};
    const u32 copy[]={2,0,0,0,0,1,0,0,0,0,width,height,1};
    p.traffic=width*height*4;
    p.blit(ctx,copy,true);
    p.gl.Finish();
    auto before=p.stats;
    auto start=std::chrono::steady_clock::now();
    bool valid=true;
    for(unsigned i=0;i<n;++i){
        if(prefetch && i+1==prefetch)
            p.download(dst,{0,0,0,width,height,1,0,0,0,0});
        const unsigned x=(i*43)%(width-w+1),y=(i*31)%(height-h+1);
        Upload r{x,y,0,w,h,1,0,0,w*4,0};
        p.transfer(2,r,{&segment,1},patch,false);
        for(unsigned row=0;row<h;++row){
            auto pixels=patch.data()+row*w*4;
            auto wanted=expected.data()+((y+row)*width+x)*4;
            valid &= !std::memcmp(pixels,wanted,w*4);
            pixels[4*(row%w)]^=u8(1+(i%251));
            wanted[4*(row%w)]^=u8(1+(i%251));
        }
        p.transfer(2,r,{&segment,1},patch,true);
    }
    p.gl.Finish();
    double us=std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count();
    auto reads=p.stats.readbacks-before.readbacks,bytes=p.stats.readbackBytes-before.readbackBytes;
    // Force a GPU read independently of the cached shadow. The next run
    // starts with another full draw so stale data cannot cross samples.
    ensure(valid,"incorrect shadow after partial uploads");
    if(!prefetch && n>=128)
        ensure(reads==96 && !dst.rendered && dst.pixels==expected,"bounded mip prefetch");
    if(!prefetch && n<=32)ensure(reads==n,"speculative read for short burst");
    dst.renderedArea(0,{0,0,width,height});
    p.download(dst,{0,0,0,width,height,1,0,0,0,0});
    ensure(valid && dst.pixels==expected,"pixel mismatch in repeated read/modify/upload");
    return {us,reads,bytes};
}
} // namespace

int main(){
    try{
        Pipeline p;
        p.context(1,true);
        for(u32 format:{67,1}){
            for(u32 id:{1,2}){
                const u32 params[]={id,2,format,0,width,height,1,1,0,0,0};
                p.create(reinterpret_cast<const u8*>(params));
                p.reference(1,id,true);
            }
            auto& src=p.find(1);
            for(unsigned i=0;i<src.pixels.size();++i)src.pixels[i]=u8((i*7)^(i>>10));
            run(p,4,0);
            for(unsigned count:{8,32,128,1024}){
                std::array<std::array<double,5>,2> times{};
                Sample last[2]{};
                for(unsigned rep=0;rep<5;++rep)
                    for(unsigned j=0;j<2;++j){
                        unsigned k=j^(rep&1);
                        last[k]=run(p,count,k?32:0);
                        times[k][rep]=last[k].us;
                    }
                for(unsigned k=0;k<2;++k){
                    std::sort(times[k].begin(),times[k].end());
                    std::printf("fmt=%u patches=%u prefetch=%u reads=%llu bytes=%llu median_us=%.1f\n",
                        format,count,k?32:0,(unsigned long long)last[k].reads,
                        (unsigned long long)last[k].bytes,times[k][2]);
                }
            }
            p.release(1);p.release(2);
        }
    }catch(const std::exception& error){
        std::fprintf(stderr,"%s\n",error.what());
        return 1;
    }
}

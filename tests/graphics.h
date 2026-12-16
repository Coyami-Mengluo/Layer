#pragma once
#include "pipeline.h"
#include "gpu.h"
#include "display.h"
#include <algorithm>
#include <iostream>

namespace layer::gfx {
// Multiple requests on one control kick must retain the same ordering as
// individual kicks. The upload reply intentionally aliases its DMA source.
inline void checkGraphicsQueue(){
    Display display;
    display.configure(320,200);
    VirtGpu gpu;
    gpu.attach(display,true);
    Bytes ram(8192);
    constexpr u32 bar=0xd2000000,avail=512,used=768,commands=1024,replies=4096;
    auto wr=[&](u32 offset,int width,u64 value){gpu.store(bar+offset,width,value,ram);};
    wr(12,4,1);wr(8,4,1);wr(12,4,1); // VirGL and VERSION_1
    wr(24,2,32);wr(32,8,0);wr(40,8,avail);wr(48,8,used);wr(28,2,1);wr(20,1,12);
    unsigned count=0;
    constexpr u64 fence=0x12345678abcdef00ULL;
    auto add=[&](u32 op){
        unsigned i=count++;
        auto* d=ram.data()+32*i;
        put64(d,commands+128*i);put32(d+8,96);put16(d+12,1);put16(d+14,2*i+1);
        put64(d+16,replies+32*i);put32(d+24,24);put16(d+28,2);
        put16(ram.data()+avail+4+2*i,2*i);
        auto* p=ram.data()+commands+128*i;
        put32(p,op);put32(p+4,1);put64(p+8,fence+i);put32(p+16,1);
        return p+24;
    };
    auto kick=[&]{put16(ram.data()+avail+2,count);wr(0x100,2,0);};
    add(0x200);add(0x200); // duplicate context, then a valid submit
    add(0x207);
    auto* image=add(0x204);
    put32(image,1);put32(image+4,2);put32(image+8,67);
    put32(image+16,2);put32(image+20,2);put32(image+24,1);put32(image+28,1);
    auto* pages=add(0x106);
    constexpr u32 pixels=replies+5*32;
    put32(pages,1);put32(pages+4,1);put64(pages+8,pixels);put32(pages+16,16);
    for(u8 i=0;i<16;++i)ram[pixels+i]=u8(32+i);
    for(u32 op:{0x205,0x206}){
        auto* box=add(op);
        put32(box+12,2);put32(box+16,2);put32(box+20,1);put32(box+32,1);
    }
    auto* bad=add(0x207);
    put32(bad,4);put32(bad+8,0xff); // invalid VirGL command, not a ring failure
    add(0x207);
    kick();
    auto stats=gpu.renderer()->stats();
    ensure(stats.handoffs==1 && stats.batches==3 && stats.errors==2 &&
           gpu.requests()==count && gpu.errors()==2,"3D queue grouping");
    ensure(le16(ram.data()+used+2)==count && gpu.load(bar+0x200,1)==1,"3D queue completion");
    for(unsigned i=0;i<count;++i){
        auto* entry=ram.data()+used+4+8*i;
        ensure(le32(entry)==2*i && le32(entry+4)==24,"3D used ring");
        if(i==5)continue; // The following transfer restored the original pixels.
        auto* reply=ram.data()+replies+32*i;
        u32 expected=i==1?0x1204:i==7?0x1205:0x1100;
        ensure(le32(reply)==expected && le32(reply+4)==1 && le64(reply+8)==fence+i &&
               le32(reply+16)==1,"3D fence or error response");
    }
    for(u8 i=0;i<16;++i)ensure(ram[pixels+i]==32+i,"3D DMA and reply ordering");
    add(0x207);kick();
    ensure(gpu.renderer()->stats().handoffs==2 && le16(ram.data()+used+2)==count,
           "single 3D request after drain");
    // Single unfenced transfers and submissions have private snapshots.
    // The producer can run ahead, but the EGL thread cannot touch the ring.
    auto* upload=add(0x205);
    put32(upload-20,0);
    put32(upload+12,2);put32(upload+16,2);put32(upload+20,1);put32(upload+32,1);
    for(unsigned i=0;i<16;++i)ram[pixels+i]=u8(i+71);
    kick();
    ensure(gpu.busy() && le16(ram.data()+used+2)==count-1,"premature GPU completion");
    std::fill_n(ram.data()+pixels,16,0);
    auto* invalid=add(0x207);
    put32(invalid-20,0);put32(invalid,4);put32(invalid+8,255);
    kick();
    put32(invalid+8,0); // hostile rewrite after the doorbell
    auto* valid=add(0x207);
    put32(valid-20,0);put32(valid,4);
    kick();
    auto* readback=add(0x206);
    put32(readback+12,2);put32(readback+16,2);put32(readback+20,1);put32(readback+32,1);
    kick();
    ensure(!gpu.busy() && gpu.renderer()->stats().queued==3 && le16(ram.data()+used+2)==count &&
           le32(ram.data()+replies+11*32)==0x1205 && le32(ram.data()+replies+12*32)==0x1100 &&
           le64(ram.data()+replies+13*32+8)==fence+13,"deferred ordering, errors and fence");
    for(u8 i=0;i<16;++i)ensure(ram[pixels+i]==71+i,"async DMA snapshot");
#ifdef LAYER_PROFILE
    auto sample=gpu.renderer()->stats();
    ensure(gpu.control.fenced==count-3 && gpu.control.grouped==1 &&
           gpu.control.submits==6 && gpu.control.transfers==2 &&
           sample.queued==3 && sample.handoffs==3,"GPU profile command accounting");
    ensure(sample.render.jobNs>=sample.render.asyncNs && sample.render.asyncNs &&
           sample.render.handoffNs && gpu.control.groupNs,"GPU profile worker timing");
#endif
    add(0x207);add(0x207);
    put16(ram.data()+32*(count-1)+14,2*(count-1)); // cyclic descriptor
    kick();
    ensure(le16(ram.data()+used+2)==count-1 && (gpu.load(bar+20,1)&64) &&
           (gpu.load(bar+0x200,1)&2) && gpu.errors()==4,"partial 3D queue failure");
    wr(20,1,0);
    std::cout<<"EGL grouped control queue, fences, DMA aliases and partial errors OK\n";
}

inline void checkGraphicsCaches(Pipeline& p){
    p.traffic=1u<<20;
    p.context(1,true);
    auto& ctx=p.contexts.at(1);
    for(u32 id:{1,2}){
        const u32 image[]={id,2,67,0,4,4,1,1,1,0,0};
        p.create(reinterpret_cast<const u8*>(image));
        p.reference(1,id,true);
    }
    auto& src=p.find(1);
    auto& dst=p.find(2);
    std::fill_n(src.pixels.begin(),64,0x23);
    std::fill_n(src.pixels.begin()+64,16,0x90);
    u32 copy[]={2,0,0,0,0,1,0,0,0,0,4,4,1};
    p.blit(ctx,copy,true);
    // A warm blit must not re-query completeness for unchanged FBOs.
    auto status=p.gl.CheckFramebufferStatus;
    if(!p.trace)p.gl.CheckFramebufferStatus=[](Id){return Id(0);};
    p.blit(ctx,copy,true);
    p.gl.CheckFramebufferStatus=status;
    copy[10]=copy[11]=2;
    copy[1]=copy[6]=1;
    p.blit(ctx,copy,true);
    copy[1]=0;
    p.blit(ctx,copy,true);
    p.download(dst,{0,0,0,4,4,1,0,0,0,0});
    p.download(dst,{0,0,0,2,2,1,0,1,0,0});
    for(unsigned i=0;i<dst.pixels.size();++i){
        bool patch=i>=64 || (i/16<2 && i%16<8);
        ensure(dst.pixels[i]==(patch?0x90:0x23),"blit/readback attachment level");
    }
    // Move a patch into the middle of a strided RGBA target.
    copy[2]=1;copy[3]=2;
    p.blit(ctx,copy,true);
    auto readBefore=p.stats.readbackBytes;
    p.download(dst,{0,0,0,4,2,1,0,0,0,0});
    ensure(p.stats.readbackBytes==readBefore && dst.rendered==1,"unrelated crop read back pixels");
    p.download(dst,{1,2,0,1,2,1,0,0,0,0});
    p.download(dst,{1,3,0,1,1,1,0,0,0,0});
    ensure(p.stats.readbackBytes==readBefore+8 && dst.rendered==1,"repeated crop");
    copy[6]=0;
    p.blit(ctx,copy,true);
    p.download(dst,{1,2,0,1,2,1,0,0,0,0});
    ensure(p.stats.readbackBytes==readBefore+16 && dst.pixels[36]==0x23,"stale readback");
    copy[6]=1;
    p.blit(ctx,copy,true);
    p.download(dst,{0,0,0,4,4,1,0,0,0,0});
    ensure(p.stats.readbackBytes==readBefore+32 && !dst.rendered && dst.pixels[36]==0x90 &&
           dst.pixels[56]==0x90 && dst.pixels[48]==0x23 && dst.pixels[60]==0x23,"cropped blit");
    dst.renderedArea(0,{3,3,9,9});
    dst.renderedArea(0,{2,2,3,3});
    dst.renderedArea(0,{6,6,9,9});
    p.download(dst,{0,0,0,4,4,1,0,0,0,0});
    ensure(p.stats.readbackBytes==readBefore+48 && !dst.rendered,"clipped damage union");
    p.release(1);p.release(2);
    ensure(!p.attachedColor && !p.readColor,"stale texture attachment");

    constexpr Id array=0x8892,index=0x8893;
    const u32 buffer[]={3,0,64,0,64,1,1,1,0,0,0};
    p.create(reinterpret_cast<const u8*>(buffer));
    auto& data=p.find(3);
    p.bindBuffer(data,array);
    auto bytes=p.stats.bufferBytes;
    auto error=p.gl.GetError;
    if(!p.trace)p.gl.GetError=[](){return Id(0x500);};
    p.bindBuffer(data,array); // no rebind or query when clean
    p.gl.GetError=error;
    p.bindBuffer(data,index);
    data.dirty(7,4);
    p.bindBuffer(data,array);
    ensure(p.stats.bufferBytes==bytes+4,"warm binding skipped dirty range");
    // Simulate a GL failure after changing the real binding. Its old name
    // must not be trusted when the next request retries.
    p.gl.GetError=[](){return Id(0x502);};
    bool rejected=false;
    try{p.bind(array,0);}catch(const Error&){rejected=true;}
    p.gl.GetError=error;
    ensure(rejected,"bind error ignored");
    p.bindBuffer(data,array);
    int bound=0;
    p.gl.GetIntegerv(0x8894,&bound);
    ensure(Id(bound)==data.buffer,"buffer binding after GL failure");
    p.release(3);
    ensure(!p.arrayBinding && !p.indexBinding,"stale buffer binding");
    p.context(1,false);
    std::cout<<"EGL warm bindings, dirty uploads, GL failures and blit mip changes OK\n";
}

inline void checkGraphicsHandles(Pipeline& p){
    auto rejects=[](auto job){
        try{job();}catch(const Error&){return true;}
        return false;
    };
    p.context(1,true);p.context(2,true);
    auto& first=p.contexts.at(1);
    auto& second=p.contexts.at(2);
    auto& b=first.sessions.at(0);
    constexpr u32 a=UINT32_MAX,c=a-32; // collide in the small object cache
    const u32 one[]={a,1},two[]={c,2},again[]={a,3};
    p.setObject(first,b,2,one);p.setObject(first,b,2,two);
    ensure(b.lookup(2,a).words[1]==1 && b.lookup(2,c).words[1]==2 &&
           b.lookup(2,a).words[1]==1,"colliding object handles");
    p.remove(b,2,a);
    ensure(rejects([&]{b.lookup(2,a);}),"deleted object still visible");
    p.setObject(first,b,2,again);
    ensure(b.lookup(2,a).words[1]==3,"reused object handle");

    const u32 image[]={a,0,64,0,32,1,1,1,0,0,0};
    p.create(reinterpret_cast<const u8*>(image));
    p.reference(1,a,true);p.reference(2,a,true);p.reference(1,a,false);
    ensure(rejects([&]{p.access(first,a);}) && &p.access(second,a)==&p.find(a),
           "resource detach leaked between contexts");
    p.release(a);
    p.create(reinterpret_cast<const u8*>(image));
    ensure(rejects([&]{p.access(second,a);}),"old attachment authorized a new resource");
    p.reference(2,a,true);
    ensure(&p.access(second,a)==&p.find(a),"reattached resource mismatch");
    p.reset();
    std::cout<<"EGL colliding handles, deletion and attachment lifetime OK\n";
}

// Cast a window onto alternating scanout targets. Each target has a
// different previous rectangle. Restore that area, redraw the window, then
// switch back from the default draw FBO and check all four borders.
inline void checkResize(Pipeline& p){
    constexpr u32 w=127,h=91;
    p.traffic=4u<<20;
    p.context(1,true);
    auto& ctx=p.contexts.at(1);
    for(u32 id:{1,2,3,4}){
        const u32 image[]={id,2,67,0,w,h,1,1,0,0,0};
        p.create(reinterpret_cast<const u8*>(image));
        p.reference(1,id,true);
        auto& data=p.find(id).pixels;
        std::fill(data.begin(),data.end(),id==2?0xee:0x17);
    }
    struct Box {u32 x,y,width,height;};
    Box old[2]={{0,0,w,h},{0,0,w,h}};
    const Box sequence[]={{13,7,47,41},{43,20,84,71},{0,0,w,h},{1,1,w-2,h-2},
                          {60,12,67,20},{0,0,w,h},{0,0,w,h},{17,2,37,29}};
    Bytes pixels(w*h*4);
    unsigned frame=0;
    for(auto box:sequence){
        unsigned slot=frame++%2,id=slot+3;
        auto paint=[&](u32 src,Box r){
            const u32 copy[]={id,0,r.x,r.y,0,src,0,0,0,0,r.width,r.height,1};
            p.blit(ctx,copy,true);
        };
        paint(1,old[slot]);
        paint(2,box);
        old[slot]=box;
        p.gl.BindFramebuffer(0x8ca9,0);
        p.drawBound=false;
        p.attachRead(p.find(id).texture,0);
        p.scan(id,pixels,0,0,w,h);
        for(u32 y=0;y<h;++y)for(u32 x=0;x<w;++x){
            bool inside=x-box.x<box.width && y-box.y<box.height;
            ensure(le32(pixels.data()+4*(w*y+x))==(inside?0xeeeeeeeeu:0x17171717u),
                   "residual pixels after resize");
        }
    }
    p.reset();
    std::cout<<"EGL resize, alternating scanout targets and damage edges OK\n";
}

// Exercise the real EGL implementation. CPU copies intentionally contain
// zeros when the render targets have already been cleared to red and green.
inline void checkGraphicsTransfers(){
    checkGraphicsQueue();
    Pipeline p;
    p.traffic=1u<<20;
    constexpr u32 w=11,h=9;
    auto& gl=p.gl;
    auto attach=[&](ImageData& image,int level){
        gl.BindFramebuffer(0x8d40,p.frame);
        p.readBound=false;
        p.attachedColor=0;
        gl.FramebufferTexture2D(0x8d40,0x8ce0,0x0de1,image.texture,level);
        ensure(gl.CheckFramebufferStatus(0x8d40)==0x8cd5,"test framebuffer");
    };
    for(u32 format:{1u,2u,67u,134u,64u,65u}){
        const u32 params[]={1,2,format,0,w,h,1,1,1,0,0};
        p.create(reinterpret_cast<const u8*>(params));
        auto& image=p.find(1);
        p.texture(image);
        attach(image,0);
        gl.ClearColor(1,0,0,1);
        gl.Clear(0x4000);
        attach(image,1);
        gl.ClearColor(0,1,0,1);
        gl.Clear(0x4000);
        p.check("test clear");
        image.rendered=3;
        auto before=p.stats;
        // Cropped rows with unrelated padding, including an odd origin.
        const Upload patch{3,1,0,3,2,1,0,0,17,0};
        Bytes src(34,0);
        for(unsigned y=0;y<2;++y)for(unsigned x=0;x<3;++x){
            auto at=17*y+x*image.bpp;
            src[at]=u8(11+x+y*5);
            if(image.bpp>1)src[at+1]=u8(88+y);
            if(image.bpp==4){src[at+2]=155;src[at+3]=123;}
        }
        p.inlineWrite(image,patch,src);
        p.texture(image);
        ensure(p.stats.textureBytes-before.textureBytes==6*image.bpp &&
               p.stats.readbacks==before.readbacks && image.rendered==3,"partial upload traffic");
        if(image.bpp<4){
            attach(image,0);
            Bytes out(w*h*4);
            gl.ReadPixels(0,0,w,h,0x1908,0x1401,out.data());
            p.check("R/RG read");
            for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x){
                bool inside=x>=3 && x<6 && y>=1 && y<3;
                auto* dest=out.data()+4*(y*w+x);
                ensure(dest[0]==(inside?11+x-3+(y-1)*5:255) &&
                       dest[1]==(inside && image.bpp==2?88+y-1:0),"R/RG rectangle");
            }
            p.release(1);
            continue;
        }
        const bool bgra=format<=2,opaque=format==2 || format==134;
        // The first pixel straddles a DMA segment boundary.
        Segment pages[]={{30,5},{1,24}};
        Bytes ram(48,0);
        auto byteAt=[&](unsigned pos)->u8&{return ram[pos<5?30+pos:1+(pos-5)];};
        Upload dma{1,3,0,2,2,1,3,0,12,0};
        for(int which=0;which<3;++which){
            Upload bad=dma;
            if(which==0)bad.stride=7;
            if(which==1)bad.offset=9'000'000'000ULL;
            if(which==2)bad.x=w-1;
            bool rejected=false;
            try{p.transfer(1,bad,pages,ram,true);}catch(const Error&){rejected=true;}
            ensure(rejected,"invalid DMA accepted");
        }
        for(unsigned y=0;y<2;++y)for(unsigned x=0;x<8;++x)
            byteAt(3+12*y+x)=u8(20+y*10+x);
        p.transfer(1,dma,pages,ram,true);
        ensure(p.stats.readbacks==before.readbacks && p.stats.subImageBytes-before.subImageBytes==40,
               "DMA write read back the target");
        std::fill(ram.begin(),ram.end(),0xcd);
        p.transfer(1,dma,pages,ram,false);
        for(unsigned y=0;y<2;++y)for(unsigned x=0;x<8;++x)
            ensure(byteAt(3+12*y+x)==(opaque && x%4==3?255:20+y*10+x),"DMA readback color");
        ensure(byteAt(2)==0xcd && byteAt(11)==0xcd && byteAt(23)==0xcd &&
               p.stats.readbackBytes-before.readbackBytes==16 && image.rendered==3,"readback bounds");
        Bytes out(w*h*4,0xcd);
        p.scan(1,out,3,1,1,1);
        ensure(out[0]==0xcd && out[4*(w+3)]==(bgra?11:155) &&
               p.stats.readbackBytes-before.readbackBytes==20,"scanout crop");
        p.scan(1,out,0,0,w,h);
        for(unsigned y=0;y<h;++y)for(unsigned x=0;x<w;++x){
            u8 blue=0,green=0,red=255,alpha=255;
            if(x>=3 && x<6 && y>=1 && y<3){
                blue=u8(11+x-3+(y-1)*5);green=u8(88+y-1);red=155;alpha=123;
                if(!bgra)std::swap(blue,red);
            }
            if(x>=1 && x<3 && y>=3 && y<5){
                blue=u8(20+10*(y-3)+4*(x-1));green=blue+1;red=blue+2;alpha=blue+3;
                if(!bgra)std::swap(blue,red);
            }
            auto* pixel=out.data()+4*(y*w+x);
            ensure(pixel[0]==blue && pixel[1]==green && pixel[2]==red &&
                   pixel[3]==(opaque?255:alpha),"neighbor pixel or channel changed");
        }
        ensure(image.rendered==2 && p.stats.readbackBytes-before.readbackBytes==20+w*h*4,
               "readback touched another mip");
        dma.level=1;dma.x=0;dma.y=0;
        p.transfer(1,dma,pages,ram,false);
        ensure(byteAt(3)==0 && byteAt(4)==255 && byteAt(5)==0,"second mip contents");
        auto reads=p.stats.readbacks;
        Bytes full((w/2)*(h/2)*4,255);
        p.inlineWrite(image,{0,0,0,w/2,h/2,1,0,1,0,0},full);
        p.transfer(1,dma,pages,ram,false);
        ensure(!image.rendered && p.stats.readbacks==reads && byteAt(3)==255,"full mip overwrite");
        p.release(1);
    }
    std::cout<<"EGL subimage, scanout, split DMA, channel order and mip levels OK\n";
    checkGraphicsCaches(p);
    checkGraphicsHandles(p);
    checkResize(p);
}
} // namespace layer::gfx

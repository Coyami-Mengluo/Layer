#pragma once
#include "pipeline.h"
#include <iostream>

namespace layer::gfx {
// Exercise the real EGL implementation. CPU copies intentionally contain
// zeros when the render targets have already been cleared to red and green.
inline void checkGraphicsTransfers(){
    Pipeline p;
    p.traffic=1u<<20;
    constexpr u32 w=11,h=9;
    auto& gl=p.gl;
    auto attach=[&](ImageData& image,int level){
        gl.BindFramebuffer(0x8d40,p.frame);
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
}
} // namespace layer::gfx

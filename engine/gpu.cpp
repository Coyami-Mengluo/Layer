#include "gpu.h"
#include "display.h"
#include <algorithm>
#include <cstring>

namespace layer {
namespace {
constexpr u32 ok=0x1100,info=0x1101,unknown=0x1200,oom=0x1201,badHead=0x1202,
              badId=0x1203,invalid=0x1205;

// EDID 1.4 for the configured virtual panel. The first detailed timing
// explicitly names the preferred mode, including non-standard portrait sizes.
void identify(u8* d,unsigned w,unsigned h){
    std::fill_n(d+1,6,0xff);
    constexpr unsigned maker=(12u<<10)|(1u<<5)|25u; // LAY
    d[8]=u8(maker>>8);d[9]=u8(maker);
    put16(d+10,1);
    d[17]=36;
    d[18]=1;d[19]=4;
    d[20]=0xa0;
    const unsigned mmw=(w*254+480)/960,mmh=(h*254+480)/960;
    d[21]=u8((mmw+5)/10);d[22]=u8((mmh+5)/10);
    d[23]=120;d[24]=6;
    constexpr u8 srgb[]={0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,0x0f,0x50,0x54};
    std::copy_n(srgb,10,d+25);
    std::fill_n(d+38,16,1);
    u8* t=d+54;
    constexpr unsigned hb=160,vb=40;
    u64 pclk=(u64(w+hb)*(h+vb)*120+5000)/10000;
    put16(t,u16(std::min<u64>(pclk,65535)));
    auto pair=[](u8* dst,unsigned a,unsigned b){
        dst[0]=u8(a);dst[1]=u8(b);dst[2]=u8(((a>>8)<<4)|(b>>8));
    };
    pair(t+2,w,hb);pair(t+5,h,vb);
    t[8]=48;t[9]=32;t[10]=0x35;
    pair(t+12,mmw,mmh);
    t[17]=0x1a;
    d[75]=0xfc;
    std::memcpy(d+77,"Layer Panel\n ",13);
    d[93]=d[111]=0x10; // unused descriptors
    unsigned sum=0;
    for(unsigned i=0;i<127;++i)sum+=d[i];
    d[127]=u8(0u-sum);
}

// Store scanout pixels as BGRA bytes. X formats never supply cursor alpha.
void normalize(u8* p,u32 pixels,u32 format){
    if(format==1||format==2)return;
    for(u32 i=0;i<pixels;++i,p+=4){
        if(format==67 || format==134)std::swap(p[0],p[2]);
        else if(format==3 || format==4)std::reverse(p,p+4);
        else std::rotate(p,p+1,p+4);
    }
}
} // namespace

bool VirtGpu::validFormat(u32 f) {
    return (f>=1 && f<=4) || f==67 || f==68 || f==121 || f==134;
}

bool VirtGpu::transfer(Resource& r,Rect box,u64 offset,std::span<const u8> ram) {
    if(!r.fits(box) || r.pages.empty())return false;
    const u64 stride=4*r.w, bytes=4*box.w;
    u64 end=0;
    for(auto page:r.pages){
        if(page.address>ram.size() || page.length>ram.size()-page.address)return false;
        end+=page.length;
    }
    if(offset>end || (box.h-1)*stride+bytes>end-offset)return false;
    size_t index=0;
    u64 preceding=0;
    for(u32 row=0;row<box.h;++row){
        auto* target=r.pixels.data()+stride*(box.y+row)+4*box.x;
        u64 src=offset+row*stride,done=0;
        while(done<bytes){
            while(index<r.pages.size() && src>=preceding+r.pages[index].length)
                preceding+=r.pages[index++].length;
            if(index>=r.pages.size())return false;
            const auto& span=r.pages[index];
            u64 at=src-preceding;
            u64 n=std::min<u64>(bytes-done,span.length-at);
            std::memcpy(target+done,ram.data()+span.address+at,n);
            done+=n;src+=n;
        }
        normalize(target,box.w,r.format);
    }
    return true;
}

bool VirtGpu::sync(u32 id,Resource& r,Rect box,bool allowStream){
    if(!r.rendered)return true;
    if(!scene || r.w>4096 || r.h>4096 || !validFormat(r.format))return false;
    if(r.pixels.empty()){
        u32 n=r.w*r.h*4;
        if(n>byteLimit-allocated)return false;
        r.pixels.resize(n);
        allocated+=n;
    }
    if(allowStream && stream && (r.format==1 || r.format==2 || r.format==67 || r.format==134))
        return true;
    return scene->scan(id,r.pixels,box.x,box.y,box.w,box.h);
}

bool VirtGpu::window(void* nativeWindow) {
    if(!scene || !output)return false;
    if(!nativeWindow && !stream)return true;
    bool was=stream;
    stream=scene->window(nativeWindow) && nativeWindow;
    if(selected && objects.at(selected).rendered){
        if(was && !stream && !sync(selected,objects.at(selected),region))
            throw Error("无法切换显示缓冲区");
        if(was || stream)present(region);
    }
    return stream;
}

int VirtGpu::publish(bool refresh,std::span<u8> pointer){
    if(!stream || !selected || !objects.at(selected).rendered)return Staged;
    if(!refresh && !output->dirty())return Unchanged;
    if(pointer.size()<16+64*64*4)throw Error("无效的光标缓冲区");
    // Multiple FLUSHes collapse into the last scanout for this display
    // interval. No GPU readback or channel swizzle on the hot path.
    // An Android cursor is an overlay. Moving it need not enqueue another
    // copy of the same desktop in SurfaceTexture's producer queue.
    int update=PointerOnly;
    if(refresh || streamDirty){
        if(!scene->display(selected,region.x,region.y,region.w,region.h)){
            window(nullptr);
            return -1;
        }
        update=Frame;
        streamDirty=false;
    }
    std::fill_n(pointer.data(),16,0);
    if(cursor && cursorX<region.w+64 && cursorY<region.h+64){
        auto& arrow=objects.at(cursor);
        if(arrow.pixels.size()==64*64*4){
            put32(pointer.data(),cursorX-hotX);
            put32(pointer.data()+4,cursorY-hotY);
            put32(pointer.data()+8,region.w);
            put32(pointer.data()+12,region.h);
            if(refresh || std::memcmp(pointer.data()+16,arrow.pixels.data(),64*64*4)){
                std::memcpy(pointer.data()+16,arrow.pixels.data(),64*64*4);
                update|=NewShape;
            }
        }
    }
    output->clean();
    return update;
}

void VirtGpu::disableScanout(){
    if(!selected)return;
    selected=0;
    streamDirty=false;
    region={};
    // Leave the legacy boot framebuffer alone until the first scanout.
    // Once enabled, both the staged and the direct path must replace the
    // last image when the guest removes the display or frees its resource.
    if(output && output->active()){
        std::fill_n(output->data.data(),size_t(output->w)*output->h*4,u8(0));
        output->damage(0,0,output->w,output->h);
        ++frames;
    }
}

void VirtGpu::present(Rect damage,bool cursorOnly){
    if(!output || !selected)return;
    const auto& r=objects.at(selected);
    const u32 w=output->w,h=output->h;
    if(damage.y+damage.h<=region.y || damage.y>=region.y+region.h ||
       damage.x+damage.w<=region.x || damage.x>=region.x+region.w)return;
    if(stream && r.rendered){
        streamDirty|=!cursorOnly;
        output->damage(0,0,w,h);
        ++frames;
        return;
    }
    // The sampler rounds down, so round up both bounds of the dirty box.
    auto scaled=[](u32 n,u32 target,u32 source){return (n*target+source-1)/source;};
    u32 low=scaled(std::max(region.y,damage.y)-region.y,h,region.h);
    u32 high=scaled(std::min(region.y+region.h,damage.y+damage.h)-region.y,h,region.h);
    u32 left=scaled(std::max(region.x,damage.x)-region.x,w,region.w);
    u32 right=scaled(std::min(region.x+region.w,damage.x+damage.w)-region.x,w,region.w);
    if(low>=high || left>=right)return;
    const Resource* arrow=cursor?&objects.at(cursor):nullptr;
    // Restore from the immutable view, never from a previous cursor overlay.
    for(u32 y=low;y<high;++y){
        u32 sy=y*region.h/h;
        auto* out=output->data.data()+y*w*4;
        const u8* in=r.pixels.data()+4*((region.y+sy)*r.w+region.x);
        if(w==region.w)
            std::memcpy(out+left*4,in+left*4,4*(right-left));
        else
            for(u32 x=left;x<right;++x)
                put32(out+x*4,le32(in+(x*region.w/w)*4));
        if(!arrow)continue;
        const i64 cy=i64(sy)+hotY-cursorY;
        if(cy<0 || cy>=arrow->h)continue;
        for(u32 x=left;x<right;++x){
            const i64 cx=i64(x*region.w/w)+hotX-cursorX;
            if(cx<0||cx>=arrow->w)continue;
            auto* pixel=arrow->pixels.data()+4*(cy*arrow->w+cx);
            unsigned a=pixel[3];
            for(unsigned k=0;k<3;k++){
                auto& color=out[4*x+k];
                color=u8((a*pixel[k]+(255-a)*color+127)/255);
            }
        }
    }
    output->damage(left,low,right,high);
    ++frames;
}

void VirtGpu::moveCursor(const Bytes& data){
    if(data.size()<40 || le32(data.data()+24))return;
    // Restore only the old pointer footprint. Both updates are combined
    // by Display before the next upload.
    auto redraw=[&](u32 id){
        if(!id || !selected)return;
        const auto& resource=objects.at(id);
        i64 x=i64(cursorX)-hotX,y=i64(cursorY)-hotY;
        i64 l=std::max<i64>(0,x),t=std::max<i64>(0,y);
        i64 r=std::min<i64>(region.w,x+resource.w),b=std::min<i64>(region.h,y+resource.h);
        if(l<r && t<b)present({region.x+u32(l),region.y+u32(t),u32(r-l),u32(b-t)},true);
    };
    if(le32(data.data())==0x300){
        if(data.size()<56)return;
        u32 id=le32(data.data()+40);
        u32 x=le32(data.data()+44),y=le32(data.data()+48);
        if(id){
            auto it=objects.find(id);
            if(it==objects.end() || it->second.w!=64 || it->second.h!=64 || x>=64 || y>=64)return;
            if(!sync(id,it->second,{0,0,64,64}))return;
        }
        auto old=cursor;
        cursor=0;
        redraw(old);
        cursor=id;hotX=x;hotY=y;
    }else if(cursor && selected){
        const auto old=cursor;
        cursor=0;
        redraw(old);
        cursor=old;
    }
    cursorX=le32(data.data()+28);cursorY=le32(data.data()+32);
    redraw(cursor);
}

Bytes VirtGpu::execute(const Bytes& req,bool pointer,std::span<u8> ram){
    ++submitted;
    const auto* p=req.data();
    if(req.size()<24 || !output)return {};
    u32 op=le32(p);
    if(pointer){
        if(op==0x300||op==0x301)moveCursor(req);
        return {};
    }
    auto response=[&](u32 code,unsigned bytes=24){
        Bytes result(bytes);
        if(code>=unknown)++rejected;
        put32(result.data(),code);
        if(le32(p+4)&1){
            put32(result.data()+4,1);
            put64(result.data()+8,le64(p+8));
            put32(result.data()+16,le32(p+16));
        }
        return result;
    };
    if(op==0x100){
        Bytes result=response(info,24+16*24);
        put32(result.data()+32,output->width());
        put32(result.data()+36,output->height());
        put32(result.data()+40,1);
        return result;
    }
    bool three=scene && (accepted[0]&virgl);
    const u32 ctx=le32(p+16);
    if(three && op==0x201)return response(scene->context(ctx,false)?ok:0x1204);
    if(req.size()<32)return response(invalid);
    u32 id=le32(p+24);
    if(three && op==0x108){
        auto result=response(0x1102,40);
        if(!id){
            put32(result.data()+24,1);
            put32(result.data()+28,1);
            put32(result.data()+32,gfx::Scene::capBytes);
        }
        return result;
    }
    if(three && op==0x109){
        if(id!=1 || le32(p+28)>1)return response(invalid);
        auto result=response(0x1103,24+gfx::Scene::capBytes);
        gfx::Scene::capabilities(result.data()+24);
        return result;
    }
    if(three && op>=0x200 && op<=0x207){
        switch(op){
            case 0x200:
                if(id>64 || id>req.size()-32 || le32(p+28))return response(invalid);
                return response(scene->context(ctx,true)?ok:0x1204);
            case 0x202:case 0x203:
                return response(scene->reference(ctx,id,op==0x202)?ok:badId);
            case 0x204:{
                if(!id || objects.contains(id))return response(badId);
                if(req.size()<72 || !scene->create(p+24))return response(invalid);
                objects.emplace(id,Resource{le32(p+32),le32(p+40),le32(p+44),{},{},true});
                auto& resource=objects.at(id);
                u32 f=resource.format;
                resource.uploadBytes=!le32(p+28)?1:(f==64 || f==65)?u8(f-63):validFormat(f)?4:0;
                return response(ok);
            }
            case 0x205:case 0x206:{
                if(req.size()<72)return response(invalid);
                id=le32(p+56);
                auto entry=objects.find(id);
                if(entry==objects.end() || !entry->second.rendered)return response(badId);
                gfx::Upload box{le32(p+24),le32(p+28),le32(p+32),le32(p+36),le32(p+40),le32(p+44),
                    le64(p+48),le32(p+60),le32(p+64),le32(p+68)};
                return response(scene->transfer(id,box,entry->second.pages,ram,op==0x205)?ok:invalid);
            }
            case 0x207:
                if(id>req.size()-32 || (id&3))return response(invalid);
                return response(scene->submit(ctx,{p+32,id})?ok:invalid);
        }
    }
    if(op==0x10a && (accepted[0]&edid)){
        if(id)return response(badHead);
        auto result=response(0x1104,32+1024);
        put32(result.data()+24,128);
        identify(result.data()+32,output->width(),output->height());
        return result;
    }
    if(op==0x101){
        if(!id||objects.contains(id))return response(badId);
        if(req.size()<40)return response(invalid);
        u32 f=le32(p+28),w=le32(p+32),h=le32(p+36);
        if(!validFormat(f)||!w||!h||w>4096||h>4096)return response(invalid);
        u32 n=w*h*4;
        if(objects.size()>=resourceLimit || n>byteLimit-allocated)return response(oom);
        // Linux dumb buffers (including the KMS front buffer) can later be
        // attached to a rendering context and used as a blit destination.
        bool shared=three && (f==1 || f==2 || f==67 || f==134);
        if(shared){
            u8 info[48]{};
            put32(info,id);put32(info+4,2);put32(info+8,f);put32(info+12,10);
            put32(info+16,w);put32(info+20,h);put32(info+24,1);put32(info+28,1);
            put32(info+40,1);
            if(!scene->create(info))return response(oom);
        }
        objects.emplace(id,Resource{f,w,h,Bytes(n),{},shared});
        if(shared)objects.at(id).uploadBytes=4;
        allocated+=n;
        return response(ok);
    }
    Rect r{};
    if(op>=0x103 && op<=0x105){
        if(req.size()<(op==0x105?56u:48u))return response(invalid);
        r={le32(p+24),le32(p+28),le32(p+32),le32(p+36)};
        if(op==0x103 && le32(p+40)!=0)return response(badHead);
        id=le32(p+(op==0x103?44:op==0x104?40:48));
        if (op==0x103 && !id) {
            disableScanout();
            return response(ok);
        }
    }
    auto entry=objects.find(id);
    if(entry==objects.end())return response(badId);
    auto& object=entry->second;
    switch(op){
        case 0x102:
            if(object.rendered && scene)scene->release(id);
            if(id==selected)disableScanout();
            if(id==cursor){cursor=0;if(selected)present(region,true);}
            allocated-=u32(object.pixels.size());
            objects.erase(entry);
            return response(ok);
        case 0x103:
            if(!object.fits(r) || !sync(id,object,r,true))return response(invalid);
#ifdef LAYER_PROFILE
            ++control.selections;
            control.resizes+=control.width!=r.w || control.height!=r.h;
            control.width=r.w;control.height=r.h;
#endif
            selected=id;region=r;
            present(region);
            return response(ok);
        case 0x104:
            if(!object.fits(r))return response(invalid);
            if(id==selected){
#ifdef LAYER_PROFILE
                ++control.flushes;
#endif
                if(!sync(id,object,r,true))return response(invalid);
                present(r);
            }
            return response(ok);
        case 0x105:
            if(object.rendered){
                gfx::Upload box{r.x,r.y,0,r.w,r.h,1,le64(p+40),0,0,0};
                return response(scene && scene->transfer(id,box,object.pages,ram,true)?ok:invalid);
            }
            return response(transfer(object,r,le64(p+40),ram)?ok:invalid);
        case 0x106:{
            u32 n=le32(p+28);
            if(!object.pages.empty() || !n || n>scatterLimit || req.size()<32+16*n)
                return response(invalid);
            std::vector<Segment> pages;
            pages.reserve(n);
            u64 bytes=0;
            for(unsigned i=0;i<n;++i){
                u64 at=le64(p+32+16*i);
                u32 length=le32(p+40+16*i);
                if(!length || at<ramBase || at-ramBase>ram.size() || length>ram.size()-(at-ramBase))return response(invalid);
                bytes+=length;
                if(bytes>byteLimit)return response(oom);
                pages.push_back({at-ramBase,length});
            }
            object.pages=std::move(pages);
            return response(ok);
        }
        case 0x107:
            object.pages.clear();
            return response(ok);
        default: return response(unknown);
    }
}
} // namespace layer

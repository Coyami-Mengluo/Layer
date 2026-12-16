#include "pipeline.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace layer::gfx {
namespace {
constexpr Id texture2d=0x0de1,rgba=0x1908,rgba8=0x8058,byte=0x1401;
bool blueFirst(u32 f){return f==1 || f==2;}
bool opaque(u32 f){return f==2 || f==134;}
void swizzle(u8* to,const u8* from,size_t count,u32 f){
    if(f==67){std::memcpy(to,from,count*4);return;}
    for(size_t x=0;x<count;++x,from+=4,to+=4){
        to[0]=from[blueFirst(f)?2:0];
        to[1]=from[1];
        to[2]=from[blueFirst(f)?0:2];
        to[3]=opaque(f)?255:from[3];
    }
}
size_t rowStride(const Upload& r,size_t width){
    size_t stride=r.stride?r.stride:width;
    ensure(stride>=width,"short transfer stride");
    return stride;
}
} // namespace

bool ImageData::color()const{return target && (format==1 || format==2 || format==67 || format==134);}
bool ImageData::depth()const{return target && (format==16 || format==19 || format==21);}
void ImageData::renderedArea(unsigned level,Rect rect){
    const auto& l=levels[level];
    rect.right=std::min(rect.right,l.w);
    rect.bottom=std::min(rect.bottom,l.h);
    if(rect.empty())return;
    auto& d=damage[level];
    const u32 bit=1u<<level;
    if(!(rendered&bit))d.pending=rect;
    else if(!d.pending.empty()){
        auto& a=d.pending;
        a={std::min(a.x,rect.x),std::min(a.y,rect.y),
           std::max(a.right,rect.right),std::max(a.bottom,rect.bottom)};
    }
    d.downloaded={};
    d.smallReads=0;
    rendered|=bit;
}
void ImageData::dirty(size_t offset,size_t length){
    if(!length)return;
    if(!target){
        indices.count=0;
        dirtyBegin=changed?std::min(dirtyBegin,offset):offset;
        dirtyEnd=changed?std::max(dirtyEnd,offset+length):offset+length;
    }
    changed=true;
}
bool ImageData::valid(const Upload& r)const{
    if(r.level>=levels.size() || r.z || r.depth!=1 || !r.width || !r.height)return false;
    auto& l=levels[r.level];
    return r.x<l.w && r.y<l.h && r.width<=l.w-r.x && r.height<=l.h-r.y;
}

Pipeline::Pipeline(){
#ifndef __ANDROID__
    trace=std::getenv("LAYER_GL_TRACE")!=nullptr;
#endif
    gl.GenFramebuffers(1,&frame);
    gl.GenFramebuffers(1,&readFrame);
    gl.GenBuffers(1,&stream);
    check("initialization");
}
Pipeline::~Pipeline(){
    reset();
    gl.DeleteFramebuffers(1,&frame);
    gl.DeleteFramebuffers(1,&readFrame);
    gl.DeleteBuffers(1,&stream);
}

void Pipeline::reset(){
    for(auto& [_,ctx]:contexts)
        for(auto& s:ctx.sessions)discard(s.second);
    contexts.clear();
    for(auto& [_,resource]:images)freeStorage(resource);
    images.clear();
    allocated=0;
    sessions=objectCount=shaderCount=programCount=0;
}

void Pipeline::check(View step){
    auto code=gl.GetError();
    if(code){
        // Never reuse speculative GL state after a failed group of calls.
        attachedColor=readColor=0;
        drawBound=readBound=false;
        activeProgram=0;
        activeUnit=boundTextures.size();
        boundTextures.fill(0);
        arrayBinding.reset();indexBinding.reset();
        attributes.fill({});
        throw Error(std::string(step)+" GL "+std::to_string(code));
    }
}
ImageData& Pipeline::find(u32 id){
    auto i=images.find(id);
    ensure(i!=images.end(),"unknown resource");
    return i->second;
}
ImageData& Pipeline::access(const Context& ctx,u32 id){
    auto entry=ctx.resources.find(id);
    if(entry==ctx.resources.end())throw Error("unattached resource "+std::to_string(id));
    return *entry->second;
}
void Pipeline::create(const u8* p){
    const u32 id=le32(p),w=le32(p+16),h=le32(p+20),last=le32(p+32);
    ImageData r;
    r.target=le32(p+4);
    r.format=le32(p+8);
    r.flags=le32(p+40);
    if(trace)std::fprintf(stderr,"Layer create %u target=%u format=%u bind=%x %ux%u depth=%u layers=%u levels=%u flags=%x\n",
        id,r.target,r.format,le32(p+12),w,h,le32(p+24),le32(p+28),last,r.flags);
    ensure(id && !images.contains(id) && images.size()<2048,"3D resource limit");
    ensure(w && h && last<=12 && le32(p+24)==1 && le32(p+28)==1 && le32(p+36)<=1 &&
        r.flags<=1,"unsupported 3D dimensions");
    if(!r.target){
        ensure(h==1 && w<=(64u<<20) && !last,"buffer dimensions");
        r.bpp=1;
    }else{
        auto limit=std::min<u32>(4096,gl.sizeLimit);
        ensure((r.target==2 || r.target==5 || (r.target==1 && h==1)) && w<=limit && h<=limit &&
               (1u<<last)<=std::max(w,h),"unsupported texture");
        if(r.color() || r.depth())r.bpp=r.format==16?2:4;
        else if(r.format==64 || r.format==65)r.bpp=r.format-63;
        else throw Error("unsupported 3D format "+std::to_string(r.format));
    }
    size_t bytes=0;
    for(unsigned i=0;i<=last;++i){
        const u32 a=std::max(1u,w>>i),b=std::max(1u,h>>i);
        r.levels.push_back({a,b,bytes});
        bytes+=size_t(a)*b*r.bpp;
    }
    ensure(bytes<=capacity-allocated,"3D memory limit");
    r.pixels.resize(bytes);
    r.dirty(0,bytes);
    images.emplace(id,std::move(r));
    allocated+=bytes;
}
void Pipeline::freeStorage(ImageData& image){
    if(image.texture){
        if(image.texture==attachedColor || image.texture==attachedDepth)attachedColor=0;
        if(image.texture==readColor)readColor=0;
        for(auto& bound:boundTextures)if(bound==image.texture)bound=0;
        gl.DeleteTextures(1,&image.texture);
    }
    if(image.buffer){
        freeBuffer(image.buffer);
        resident-=image.pixels.size();
    }
}

void Pipeline::freeBuffer(Id object){
    if(arrayBinding==object)arrayBinding.reset();
    if(indexBinding==object)indexBinding.reset();
    for(auto& a:attributes)if(a.buffer==object)a={};
    gl.DeleteBuffers(1,&object);
}

void Pipeline::bind(Id target,Id object){
    auto& bound=target==0x8892?arrayBinding:indexBinding;
    if(!trace && bound==object)return;
    gl.BindBuffer(target,object);
    check("bind buffer");
    bound=object;
}

// Resource storage stays on the GPU until destruction. The host buffer is
// always populated from the private, validated copy, never guest addresses.
void Pipeline::bindBuffer(ImageData& image,Id target){
    ensure(!image.target,"buffer type");
    if(!image.buffer){
        ensure(image.pixels.size()<=bufferLimit-resident,"resident buffer budget");
        Id object=0;
        gl.GenBuffers(1,&object);
        ensure(object!=0,"GL buffer limit");
        try{
            bind(target,object);
            gl.BufferData(target,ptrdiff_t(image.pixels.size()),image.pixels.data(),0x88e8);
            check("allocate buffer");
        }catch(...){
            freeBuffer(object);
            throw;
        }
        image.buffer=object;
        resident+=image.pixels.size();
        stats.bufferBytes+=image.pixels.size();
    }else{
        bind(target,image.buffer);
        if(!image.changed)return;
        auto from=image.dirtyBegin,to=image.dirtyEnd;
        ensure(from<to && to<=image.pixels.size(),"buffer update range");
        gl.BufferSubData(target,ptrdiff_t(from),ptrdiff_t(to-from),image.pixels.data()+from);
        check("update buffer");
        stats.bufferBytes+=to-from;
    }
    image.changed=false;
}

void Pipeline::release(u32 id){
    auto entry=images.find(id);
    if(entry==images.end())return;
    freeStorage(entry->second);
    allocated-=entry->second.pixels.size();
    for(auto& [_,ctx]:contexts)ctx.resources.erase(id);
    images.erase(entry);
}

void Pipeline::context(u32 id,bool create){
    ensure(id!=0,"null context");
    if(create){
        ensure(contexts.size()<64 && sessions<128 && !contexts.contains(id),"invalid context");
        contexts[id].sessions.try_emplace(0);
        ++sessions;
    }else{
        auto entry=contexts.find(id);
        ensure(entry!=contexts.end(),"unknown context");
        for(auto& s:entry->second.sessions)discard(s.second);
        sessions-=unsigned(entry->second.sessions.size());
        contexts.erase(entry);
    }
}
void Pipeline::reference(u32 id,u32 resource,bool add){
    auto entry=contexts.find(id);
    auto image=images.find(resource);
    ensure(entry!=contexts.end() && image!=images.end(),"unknown context or resource");
    if(add)entry->second.resources.try_emplace(resource,&image->second);
    else entry->second.resources.erase(resource);
}

void Pipeline::transfer(u32 id,const Upload& r,std::span<const Segment> pages,
                         std::span<u8> ram,bool toHost){
    auto& image=find(id);
    ensure(image.valid(r) && !image.depth(),"transfer bounds");
    auto& level=image.levels[r.level];
    const size_t bytes=size_t(r.width)*image.bpp;
    // A zero stride refers to the full guest image row. An explicit DMA
    // stride may describe a tightly packed subrectangle in its own buffer.
    const size_t stride=!r.stride && image.target?image.rowBytes(r.level):rowStride(r,bytes);
    u64 extent=0;
    for(auto [address,size]:pages){
        ensure(size && address<=ram.size() && size<=ram.size()-address,"DMA bounds");
        extent+=size;
    }
    ensure(r.offset<=extent && u64(stride)*(r.height-1)+bytes<=extent-r.offset,"transfer extent");
    if(!toHost){
#ifdef LAYER_PROFILE
        auto& log=stats.render;
        ++log.reads3d;
        log.readPixels3d+=u64(r.width)*r.height;
        log.sameImage+=id==log.lastId;
        log.lastId=id;
        log.bgra+=image.format==1;log.bgrx+=image.format==2;
        log.rgba+=image.format==67;log.rgbx+=image.format==134;
        if(u64(r.width)*r.height<=4096){
            ++log.small3d;
            log.readW=r.width;log.readH=r.height;
            log.sourceW=level.w;log.sourceH=level.h;
        }
#endif
        download(image,r);
    }
    u64 start=0;
    size_t index=0;
    for(u32 y=0;y<r.height;++y){
        u64 first=r.offset+stride*y;
        u8* row=image.pixels.data()+level.offset+(y+r.y)*image.rowBytes(r.level)+r.x*image.bpp;
        size_t done=0;
        while(done<bytes){
            while(index<pages.size() && first>=start+pages[index].length)
                start+=pages[index++].length;
            ensure(index<pages.size(),"DMA extent");
            auto part=pages[index];
            auto offset=first-start;
            size_t n=std::min<size_t>(bytes-done,part.length-offset);
            auto* m=ram.data()+part.address+offset;
            if(toHost)std::memcpy(row+done,m,n);
            else std::memcpy(m,row+done,n);
            done+=n;
            first+=n;
        }
    }
    if(toHost)edited(image,r);
}

void Pipeline::inlineWrite(ImageData& image,const Upload& r,std::span<const u8> source){
    ensure(image.valid(r) && !image.depth(),"inline upload bounds");
    size_t bytes=size_t(r.width)*image.bpp,stride=rowStride(r,bytes);
    ensure(stride*(r.height-1)+bytes<=source.size(),"short inline data");
    account(bytes*r.height);
    auto start=image.levels[r.level].offset+r.y*image.rowBytes(r.level)+r.x*image.bpp;
    for(u32 row=0;row<r.height;++row)
        std::memcpy(image.pixels.data()+start+row*image.rowBytes(r.level),source.data()+row*stride,bytes);
    edited(image,r);
}

// Before first use the CPU copy is authoritative. Once a texture has
// storage, the GPU may own pixels outside this rectangle. Do not download
// those pixels or overwrite them with the stale CPU copy.
void Pipeline::edited(ImageData& image,const Upload& r){
    auto [w,h,base]=image.levels[r.level];
    size_t pitch=image.rowBytes(r.level),bytes=size_t(r.width)*image.bpp;
    size_t start=base+r.y*pitch+r.x*image.bpp;
    if(!image.target || image.changed){
        image.dirty(start,size_t(r.height-1)*pitch+bytes);
        return;
    }
    ensure(image.texture && !image.depth(),"texture update");
    const u8* data=image.pixels.data()+start;
    bool strided=r.width!=w && r.height>1;
    if(image.bpp==4 && image.format!=67){
        scratch.resize(bytes*r.height);
        for(unsigned y=0;y<r.height;++y)
            swizzle(scratch.data()+y*bytes,data+y*pitch,r.width,image.format);
        data=scratch.data();
        strided=false;
    }
    bindImage(15,image.texture);
    constexpr Id unpackRowLength=0x0cf2;
    if(strided)gl.PixelStorei(unpackRowLength,int(w));
    gl.TexSubImage2D(texture2d,r.level,r.x,r.y,r.width,r.height,
                     image.bpp==1?0x1903:image.bpp==2?0x8227:rgba,byte,data);
    if(strided)gl.PixelStorei(unpackRowLength,0);
    check("texture rectangle");
    pendingGpu=true;
    stats.textureBytes+=bytes*r.height;
    stats.subImageBytes+=bytes*r.height;
    image.damage[r.level].downloaded={};
    if(r.width==w && r.height==h)image.rendered&=~(1u<<r.level);
}

// Attaching an existing texture to an FBO does not require binding it to
// a texture unit. Only allocate/upload here on first use or replacement.
void Pipeline::storage(ImageData& image){
    if(image.texture && !image.changed)return;
    texture(image);
}

void Pipeline::useProgram(Id program){
    if(activeProgram!=program || trace)gl.UseProgram(program);
    activeProgram=program;
}
void Pipeline::deleteProgram(Id program){
    if(activeProgram==program)activeProgram=0;
    gl.DeleteProgram(program);
}
void Pipeline::bindImage(unsigned unit,Id name){
    ensure(unit<boundTextures.size() && name,"texture binding");
    if(activeUnit!=unit || trace)gl.ActiveTexture(0x84c0+unit);
    activeUnit=unit;
    if(boundTextures[unit]!=name || trace)gl.BindTexture(texture2d,name);
    boundTextures[unit]=name;
}
void Pipeline::texture(ImageData& image,unsigned unit){
    ensure(image.target!=0,"expected texture");
    if(!image.texture)gl.GenTextures(1,&image.texture);
    bindImage(unit,image.texture);
    if(!image.changed)return;
    gl.TexParameteri(texture2d,0x2800,0x2600);
    gl.TexParameteri(texture2d,0x2801,0x2600);
    gl.TexParameteri(texture2d,0x2802,0x812f);
    gl.TexParameteri(texture2d,0x2803,0x812f);
    gl.TexParameteri(texture2d,0x813d,int(image.levels.size()-1));
    gl.PixelStorei(0x0cf5,1);
    for(unsigned i=0;i<image.levels.size();++i){
        auto [w,h,offset]=image.levels[i];
        auto* data=image.pixels.data()+offset;
        if(image.depth()){
            // Keep the GLES attachment packed. Never expose uninitialised
            // driver memory to the VM, even before the first clear.
            scratch.assign(size_t(w)*h*4,0);
            gl.TexImage2D(texture2d,i,0x88f0,w,h,0,0x84f9,0x84fa,scratch.data());
        }else if(image.bpp<4){
            gl.TexImage2D(texture2d,i,image.bpp==1?0x8229:0x822b,w,h,0,
                image.bpp==1?0x1903:0x8227,byte,data);
        }else{
            if(image.format!=67){
                scratch.resize(size_t(w)*h*4);
                swizzle(scratch.data(),data,w*h,image.format);
                data=scratch.data();
            }
            gl.TexImage2D(texture2d,i,rgba8,w,h,0,rgba,byte,data);
        }
    }
    check("texture storage");
    pendingGpu=true;
    stats.textureBytes+=image.depth()?image.pixels.size()/image.bpp*4:image.pixels.size();
    image.changed=false;
}
void Pipeline::download(ImageData& image,const Upload& r){
    const u32 bit=1u<<r.level;
    if(!(image.rendered&bit))return;
    ensure(image.color() && image.texture,"unreadable attachment");
    auto [w,h,offset]=image.levels[r.level];
    auto& d=image.damage[r.level];
    // An unknown damage extent (e.g. an external render) means the full mip.
    auto area=d.pending.empty()?ImageData::Rect{0,0,w,h}:d.pending;
    ImageData::Rect crop{std::max(r.x,area.x),std::max(r.y,area.y),
                         std::min(r.x+r.width,area.right),std::min(r.y+r.height,area.bottom)};
    if(crop.empty() || d.downloaded.contains(crop))return;
    // Dense CPU read/modify/upload sequences on one rendered mip would
    // otherwise synchronize GL once per patch. Promote only a sustained
    // burst, and never read more than 2 MiB speculatively. Partial uploads
    // update both copies; any GL draw invalidates the shadow again.
    const u64 pixels=u64(crop.right-crop.x)*(crop.bottom-crop.y);
    const u64 dirty=u64(area.right-area.x)*(area.bottom-area.y);
    if(pixels<=4096 && dirty<=512*1024 && !crop.contains(area) && ++d.smallReads>=96){
        crop=area;
#ifdef LAYER_PROFILE
        ++stats.render.prefetched;
#endif
    }
    attachRead(image.texture,r.level);
    u32 width=crop.right-crop.x,height=crop.bottom-crop.y;
    size_t bytes=size_t(width)*4;
    auto* to=image.pixels.data()+offset+(size_t(crop.y)*w+crop.x)*4;
    bool direct=image.format==67;
    bool strided=direct && width!=w && height>1;
    constexpr Id packRowLength=0x0d02;
    if(!direct)scratch.resize(bytes*height);
    if(strided)gl.PixelStorei(packRowLength,int(w));
    gl.ReadPixels(crop.x,crop.y,width,height,rgba,byte,direct?to:scratch.data());
    if(strided)gl.PixelStorei(packRowLength,0);
    check("read pixels");
    if(!direct)
        for(unsigned y=0;y<height;++y)
            swizzle(to+y*image.rowBytes(r.level),scratch.data()+y*bytes,width,image.format);
    if(crop.contains(area))image.rendered&=~bit;
    d.downloaded=crop;
    ++stats.readbacks;
    stats.readbackBytes+=bytes*height;
}

void Pipeline::scan(u32 id,Bytes& output,u32 x,u32 y,u32 w,u32 h){
    auto& image=find(id);
    ensure(image.color() && image.valid({x,y,0,w,h,1,0,0,0,0}),"unsupported scanout");
    auto pitch=image.rowBytes(0);
    ensure(output.size()==pitch*image.levels[0].h,"scanout size");
#ifdef LAYER_PROFILE
    const u64 before=stats.readbacks;
#endif
    download(image,{x,y,0,w,h,1,0,0,0,0});
#ifdef LAYER_PROFILE
    stats.render.scanReads+=stats.readbacks-before;
#endif
    for(unsigned j=0;j<h;++j){
        size_t at=(y+j)*pitch+x*4;
        auto* dst=output.data()+at;
        auto* src=image.pixels.data()+at;
        if(blueFirst(image.format))std::memcpy(dst,src,4*w);
        else swizzle(dst,src,w,image.format==134?2:1);
    }
}
} // namespace layer::gfx

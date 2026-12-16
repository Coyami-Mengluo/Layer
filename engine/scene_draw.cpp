#include "pipeline.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace layer::gfx {
namespace {
constexpr Id tex2d=0x0de1,framebuffer=0x8ca9,color0=0x8ce0,depthStencil=0x821a;
constexpr Id rgba=0x4000,depthBit=0x100,stencilBit=0x400;
constexpr Id nearest=0x2600,linear=0x2601,arrayBuffer=0x8892,indexBuffer=0x8893;
constexpr Id depthTest=0xb71,stencilTest=0xb90,scissorTest=0xc11,blendTest=0xbe2;
Id equation(unsigned i){
    constexpr Id modes[]={0x8006,0x800a,0x800b,0x8007,0x8008};
    ensure(i<5,"blend equation");
    return modes[i];
}
Id factor(unsigned i){
    switch(i){
        case 1:return 1;
        case 2:return 0x300;
        case 3:return 0x302;
        case 4:return 0x304;
        case 5:return 0x306;
        case 6:return 0x308;
        case 7:return 0x8001;
        case 8:return 0x8003;
        case 0:case 17:return 0;
        case 18:return 0x301;
        case 19:return 0x303;
        case 20:return 0x305;
        case 21:return 0x307;
        case 23:return 0x8002;
        case 24:return 0x8004;
        default:throw Error("blend factor");
    }
}
void clip(Gl& gl,Batch& b,ImageData& color){
    if(b.clipped && b.state[2] && (b.lookup(2,b.state[2]).words[1]&(1<<14))){
        auto& c=b.clip;
        gl.Enable(scissorTest);
        gl.Scissor(c[0],c[1],std::max(0,int(c[2])-int(c[0])),std::max(0,int(c[3])-int(c[1])));
        color.renderedArea(0,{c[0],c[1],c[2],c[3]});
    }else{
        gl.Disable(scissorTest);
        color.renderedArea(0,{0,0,color.levels[0].w,color.levels[0].h});
    }
}
void blend(Gl& gl,Batch& b){
    u32 settings=b.state[1]?b.lookup(1,b.state[1]).words[3]:(15u<<27);
    auto mask=settings>>27;
    gl.ColorMask(mask&1,(mask>>1)&1,(mask>>2)&1,(mask>>3)&1);
    if(settings&1){
        gl.Enable(blendTest);
        gl.BlendColor(b.blend[0],b.blend[1],b.blend[2],b.blend[3]);
        gl.BlendEquationSeparate(equation((settings>>1)&7),equation((settings>>14)&7));
        gl.BlendFuncSeparate(factor((settings>>4)&31),factor((settings>>9)&31),
                             factor((settings>>17)&31),factor((settings>>22)&31));
    }else gl.Disable(blendTest);
}
void depth(Gl& gl,Batch& b){
    gl.Disable(depthTest);
    gl.Disable(stencilTest);
    if(!b.depth || !b.state[3])return;
    auto& p=b.lookup(3,b.state[3]).words;
    ensure(!(p[1]&256),"alpha test");
    if(p[1]&1){
        gl.Enable(depthTest);
        gl.DepthMask((p[1]>>1)&1);
        gl.DepthFunc(0x200+((p[1]>>2)&7));
    }
    if(p[2]&1){
        gl.Enable(stencilTest);
        constexpr Id fn[]={0x1e00,0,0x1e01,0x1e02,0x1e03,0x150a,0x8507,0x8508};
        for(unsigned i=0;i<2;++i){
            unsigned side=i?0x405:0x404;
            u32 s=i && (p[3]&1)?p[3]:p[2];
            gl.StencilFuncSeparate(side,0x200+((s>>1)&7),u8(b.stencil>>(8*i)),(s>>13)&255);
            gl.StencilMaskSeparate(side,(s>>21)&255);
            gl.StencilOpSeparate(side,fn[(s>>4)&7],fn[(s>>10)&7],fn[(s>>7)&7]);
        }
    }
}
void constants(Gl& gl,int slot,const Stage& stage,unsigned count){
    if(!count || slot<0)return;
    if(stage.uniforms.size()>=count*4){
        gl.Uniform4fv(slot,count,stage.uniforms.data());
    }else{
        std::array<float,192*4> values{};
        ensure(count<=192,"constant count");
        std::copy(stage.uniforms.begin(),stage.uniforms.end(),values.begin());
        gl.Uniform4fv(slot,count,values.data());
    }
}
} // namespace

// Readback, direct presentation and blits share one read FBO. Mip levels
// matter even when the texture name has not changed.
void Pipeline::attachRead(Id color,u32 level){
    constexpr Id read=0x8ca8;
    if(!readBound || trace)gl.BindFramebuffer(read,readFrame);
    readBound=true;
    if(!trace && readColor==color && readLevel==level)return;
    readColor=0;
    gl.FramebufferTexture2D(read,color0,tex2d,color,int(level));
    ensure(gl.CheckFramebufferStatus(read)==0x8cd5,"read framebuffer");
    check("read attachment");
    readColor=color;
    readLevel=level;
}

void Pipeline::attachDraw(Id color,u32 level,Id depthTexture){
    if(!drawBound || trace)gl.BindFramebuffer(framebuffer,frame);
    drawBound=true;
    if(!trace && attachedColor==color && attachedDepth==depthTexture && drawLevel==level)return;
    attachedColor=0;
    gl.FramebufferTexture2D(framebuffer,color0,tex2d,color,int(level));
    gl.FramebufferTexture2D(framebuffer,depthStencil,tex2d,depthTexture,0);
    ensure(gl.CheckFramebufferStatus(framebuffer)==0x8cd5,"draw framebuffer");
    check("draw attachments");
    attachedColor=color;
    attachedDepth=depthTexture;
    drawLevel=level;
}

void Pipeline::target(Context& ctx,Batch& b){
    auto& color=access(ctx,b.lookup(8,b.color).words[1]);
    ensure(color.color(),"color attachment");
    storage(color);
    Id depthTexture=0;
    if(b.depth){
        auto& z=access(ctx,b.lookup(8,b.depth).words[1]);
        ensure(z.depth() && z.levels[0].w==color.levels[0].w && z.levels[0].h==color.levels[0].h,
               "depth attachment");
        storage(z);
        depthTexture=z.texture;
    }
    attachDraw(color.texture,0,depthTexture);
#ifdef LAYER_PROFILE
    stats.render.target(color.levels[0].w,color.levels[0].h);
#endif
    clip(gl,b,color);
}

void Pipeline::clear(Context& ctx,Batch& b,Words p){
    auto& dst=access(ctx,b.lookup(8,b.color).words[1]);
    account(dst.rowBytes(0)*dst.levels[0].h);
    target(ctx,b);
    gl.ColorMask(1,1,1,1);
    gl.DepthMask(1);
    gl.StencilMaskSeparate(0x408,255);
    gl.ClearColor(std::bit_cast<float>(p[1]),std::bit_cast<float>(p[2]),
        std::bit_cast<float>(p[3]),std::bit_cast<float>(p[4]));
    gl.ClearDepthf(float(std::bit_cast<double>(u64(p[5])|(u64(p[6])<<32))));
    gl.ClearStencil(p[7]&255);
    gl.Clear(((p[0]&1)?depthBit:0)|((p[0]&2)?stencilBit:0)|((p[0]&4)?rgba:0));
    check("clear");
    pendingGpu=true;
}

Program Pipeline::link(Batch& b){
    u32 vertex=b.stages[0].program,fragment=b.stages[1].program;
    u64 key=(u64(vertex)<<32)|fragment;
    auto found=b.programs.find(key);
    if(found!=b.programs.end())return found->second;
    ensure(programCount<128,"program limit");
    auto compile=[&](u32 handle,bool frag){
        auto& o=b.lookup(4,handle);
        if(o.native)return o.native;
        ensure(o.source.size()==o.words[2],"incomplete shader");
        o.shader=translateShader(o.source,frag);
        auto* source=o.shader.glsl.c_str();
        Id shader=gl.CreateShader(frag?0x8b30:0x8b31);
        ensure(shader!=0,"GL shader limit");
        gl.ShaderSource(shader,1,&source,nullptr);
        gl.CompileShader(shader);
        int ok=0;
        gl.GetShaderiv(shader,0x8b81,&ok);
        if(!ok){
            char log[360]{};
            gl.GetShaderInfoLog(shader,sizeof(log)-1,nullptr,log);
            gl.DeleteShader(shader);
            throw Error(std::string("shader compile: ")+log);
        }
        o.native=shader;
        return shader;
    };
    Id vs=compile(vertex,false),fs=compile(fragment,true);
    Id program=gl.CreateProgram();
    ensure(program!=0,"GL program limit");
    gl.AttachShader(program,vs);gl.AttachShader(program,fs);
    gl.LinkProgram(program);
    int ok=0;
    gl.GetProgramiv(program,0x8b82,&ok);
    if(!ok){
        char log[360]{};
        gl.GetProgramInfoLog(program,sizeof(log)-1,nullptr,log);
        deleteProgram(program);
        throw Error(std::string("shader link: ")+log);
    }
    // Uniform locations and texture unit assignments only change when the
    // shader pair is relinked. Programs are private to the batch.
    Program linked{program,gl.GetUniformLocation(program,"layerView"),
                   gl.GetUniformLocation(program,"vc[0]"),gl.GetUniformLocation(program,"fc[0]")};
    try{
        useProgram(program);
        unsigned mask=b.lookup(4,fragment).shader.samplers;
        for(unsigned i=0;i<16;++i)if(mask&(1u<<i))
            gl.Uniform1i(gl.GetUniformLocation(program,("s"+std::to_string(i)).c_str()),i);
        check("shader uniforms");
        b.programs.emplace(key,linked);
    }catch(...){
        deleteProgram(program);
        throw;
    }
    ++programCount;
    return linked;
}

void Pipeline::bindTexture(Context& ctx,Batch& b,unsigned unit){
    auto& stage=b.stages[1];
    auto& view=b.lookup(6,stage.views[unit]).words;
    auto& image=access(ctx,view[1]);
    ensure(view[1]!=b.lookup(8,b.color).words[1] &&
           (!b.depth || view[1]!=b.lookup(8,b.depth).words[1]),"invalid feedback");
    texture(image,unit);
    u32 mode=stage.samplers[unit]?b.lookup(7,stage.samplers[unit]).words[1]:0;
    if(image.configured && image.sampler==mode && image.swizzle==view[5])return;
    image.configured=false;
    auto wrap=[](unsigned n){return n==0?0x2901:n==4?0x8370:0x812f;};
    gl.TexParameteri(tex2d,0x2802,wrap(mode&7));
    gl.TexParameteri(tex2d,0x2803,wrap((mode>>3)&7));
    gl.TexParameteri(tex2d,0x2800,!image.depth() && (mode&(1<<13))?linear:nearest);
    gl.TexParameteri(tex2d,0x2801,!image.depth() && (mode&(1<<9))?linear:nearest);
    constexpr Id channels[]={0x1903,0x1904,0x1905,0x1906,0,1};
    for(unsigned i=0;i<4;++i){
        auto swizzle=(view[5]>>(3*i))&7;
        ensure(swizzle<6,"texture swizzle");
        gl.TexParameteri(tex2d,0x8e42+i,channels[swizzle]);
    }
    check("texture view");
    image.configured=true;
    image.sampler=mode;
    image.swizzle=view[5];
}

void Pipeline::draw(Context& ctx,Batch& b,Words p){
    const u32 count=p[1],mode=p[2];
    if(!count || !p[4])return;
    ensure(count<=65536 && mode<=6 && p[4]==1 && !p[6] && !p[7] && !p[11],"unsupported draw");
    auto& layout=b.lookup(5,b.state[5]).words;
    u32 attr=u32(layout.size()-1)/4;
    ensure(attr && count<=budget/attr,"draw budget");
    budget-=count*attr;
    // Validate the entire fetch first. An index is always relative to a
    // private, bounds-checked resource. No client memory pointers are used.
    struct Attribute {
        ImageData* image;
        size_t start;
        unsigned width, components, stride;
    };
    std::array<Attribute,16> inputs{};
    ImageData* indices=nullptr;
    size_t first=0;
    const u32 indexStride=b.indices.stride;
    i64 bias=0,lo=p[0],hi=lo+count-1;
    auto element=[&](unsigned i)->u32 {
        auto* q=indices->pixels.data()+first+size_t(i)*indexStride;
        return indexStride==1?*q:indexStride==2?le16(q):le32(q);
    };
    if(p[3]){
        indices=&access(ctx,b.indices.id);
        // VirGL v1 mirrors a nonzero first index in SET_INDEX_BUFFER.
        first=p[0]?size_t(p[0])*indexStride:b.indices.position;
        ensure(!indices->target && indexStride &&
               first+size_t(count)*indexStride<=indices->pixels.size(),"index range");
        auto& cache=indices->indices;
        if(cache.count!=count || cache.start!=first || cache.width!=indexStride){
            u32 low=UINT32_MAX,high=0;
            for(unsigned i=0;i<count;++i){
                auto v=element(i);
                low=std::min(low,v);
                high=std::max(high,v);
            }
            cache={first,indexStride,count,low,high};
        }
        bias=i32(p[5]);
        lo=cache.low+bias;
        hi=cache.high+bias;
    }
    ensure(lo>=0 && hi<=UINT32_MAX,"vertex index");
    u64 base=indices?u64(bias):p[0];
    bool buffered=!indices || (bias>=0 && first%indexStride==0);
    size_t needed=indices && !indices->buffer?indices->pixels.size():0;
    for(unsigned a=0;a<attr;++a){
        auto format=layout[4+4*a];
        bool fp=format>=28 && format<=31;
        bool shorts=format>=60 && format<=63;
        ensure(fp || shorts || (format>=64 && format<=67),"vertex format");
        unsigned components=format-(fp?27:shorts?59:63);
        unsigned width=fp?4:shorts?2:1;
        const auto v=b.vertices[layout[3+4*a]];
        auto& buf=access(ctx,v.id);
        ensure(!buf.target,"vertex buffer");
        size_t start=size_t(v.position)+layout[1+4*a];
        size_t end=start+components*width;
        ensure(end<=buf.pixels.size() && u64(hi)*v.stride<=buf.pixels.size()-end,"vertex range");
        inputs[a]={&buf,start,width,components,v.stride};
        // The CPU packing path handles negative bases, large strides,
        // repeated attributes and layouts unaligned for the mobile driver.
        buffered&=v.stride && v.stride<=2048 && v.stride%width==0 && start%width==0;
        if(!buf.buffer && &buf!=indices){
            bool seen=false;
            for(unsigned k=0;k<a;++k)seen|=inputs[k].image==&buf;
            if(!seen)needed+=buf.pixels.size();
        }
    }
    buffered&=needed<=bufferLimit-resident;
    if(!buffered){
        vertices.resize(size_t(count)*attr*4);
        for(unsigned i=0;i<count;++i){
            size_t vertex=indices?size_t(element(i)+bias):size_t(p[0])+i;
            for(unsigned a=0;a<attr;++a){
                auto& v=inputs[a];
                const auto* src=v.image->pixels.data()+v.start+vertex*v.stride;
                auto* dst=vertices.data()+4*(i*attr+a);
                for(unsigned k=0;k<4;++k)
                    dst[k]=k>=v.components?float(k==3):v.width==4?std::bit_cast<float>(le32(src+k*4)):
                         v.width==2?float(int16_t(le16(src+k*2))):float(src[k])/255.f;
            }
        }
    }
    auto program=link(b);
    auto& vs=b.lookup(4,b.stages[0].program).shader;
    auto& fs=b.lookup(4,b.stages[1].program).shader;
    ensure((vs.attributes>>attr)==0,"unbound vertex input");
    target(ctx,b);
    useProgram(program.id);
    u32 rs=b.state[2]?b.lookup(2,b.state[2]).words[1]:0;
    if(rs&8)return;
    auto cull=(rs>>8)&3;
    if(cull){
        gl.Enable(0xb44);
        gl.CullFace(cull==1?0x404:cull==2?0x405:0x408);
        gl.FrontFace((rs&0x8000)?0x901:0x900);
    }else gl.Disable(0xb44);
    depth(gl,b);blend(gl,b);
    auto& v=b.viewport;
    auto dx=std::abs(v[0]),dy=std::abs(v[1]);
    ensure(dx<=8192 && dy<=8192,"viewport size");
    gl.Viewport(int(std::round(v[3]-dx)),int(std::round(v[4]-dy)),int(std::round(dx*2)),int(std::round(dy*2)));
    bool halfZ=rs&4;
    gl.DepthRangef(halfZ?v[5]:v[5]-v[2],v[5]+v[2]);
    float view[]={v[0]<0?-1.f:1.f,v[1]<0?-1.f:1.f,halfZ?2.f:1.f,halfZ?-1.f:0.f};
    gl.Uniform4fv(program.view,1,view);
    constants(gl,program.vertex,b.stages[0],vs.constants);
    constants(gl,program.fragment,b.stages[1],fs.constants);
    for(unsigned k=0;k<16;++k)if(fs.samplers&(1u<<k))bindTexture(ctx,b,k);
    if(buffered && indices)bindBuffer(*indices,indexBuffer);
    else bind(indexBuffer,0);
    if(!buffered){
        bind(arrayBuffer,stream);
        gl.BufferData(arrayBuffer,ptrdiff_t(vertices.size()*4),vertices.data(),0x88e0);
        stats.bufferBytes+=vertices.size()*4;
    }
    bool checkInputs=trace || !buffered || enabledAttributes!=attr;
    while(enabledAttributes>attr)gl.DisableVertexAttribArray(--enabledAttributes);
    while(enabledAttributes<attr)gl.EnableVertexAttribArray(enabledAttributes++);
    for(unsigned i=0;i<attr;++i){
        auto& current=attributes[i];
        AttributeBinding next{stream,0x1406,4,attr*16,i*16};
        if(buffered){
            auto& v=inputs[i];
            const Id type=v.width==4?0x1406:v.width==2?0x1402:0x1401;
            const uintptr_t offset=v.start+base*v.stride;
            next={v.image->buffer,type,v.components,v.stride,offset};
            // A pointer captures its array buffer. Another attribute can
            // bind a different buffer without changing this one.
            if(!trace && next.buffer && !v.image->changed && current==next)continue;
            bindBuffer(*v.image,arrayBuffer);
            next.buffer=v.image->buffer;
        }
        if(trace || current!=next){
            checkInputs=true;
            gl.VertexAttribPointer(i,int(next.components),next.type,next.type==0x1401,
                                   int(next.stride),reinterpret_cast<const void*>(next.offset));
            current=next;
        }
    }
    // Never issue a draw with a failed stream upload or changed input
    // layout. Stable draws share the error boundary of their SUBMIT.
    if(checkInputs)check("draw state");
    if(buffered && indices){
        const Id type=indexStride==4?0x1405:indexStride==2?0x1403:0x1401;
        gl.DrawElements(mode,count,type,reinterpret_cast<const void*>(first));
    }else gl.DrawArrays(mode,0,count);
    if(trace)check("draw");
    pendingGpu=true;
    if(buffered)++stats.bufferedDraws;
    ++stats.draws;stats.vertices+=count;
}

void Pipeline::blit(Context& ctx,Words p,bool copy){
    auto& dst=access(ctx,p[copy?0:3]);
    auto& src=access(ctx,p[copy?5:12]);
    if(copy && !src.target && !dst.target){
        ensure(p[2]<=dst.pixels.size() && p[7]<=src.pixels.size() &&
               p[10]<=dst.pixels.size()-p[2] && p[10]<=src.pixels.size()-p[7],"buffer copy bounds");
        account(p[10]);
        std::memmove(dst.pixels.data()+p[2],src.pixels.data()+p[7],p[10]);
        dst.dirty(p[2],p[10]);
        return;
    }
    u32 to=p[copy?1:4],from=p[copy?6:13];
    ensure((&dst!=&src || to!=from) && src.color() && dst.color() &&
           to<dst.levels.size() && from<src.levels.size(),"incompatible copy");
    if(copy)ensure(!p[4] && !p[9] && p[12]==1,"image layers");
    else ensure(!p[8] && p[11]==1 && !p[17] && p[20]==1 &&
                !(p[0]&0x1c00) && (p[0]&255)==15,"blit mode");
    auto box=[&](const Level& level,unsigned at,unsigned size){
        i64 x=i32(p[at]),y=i32(p[at+1]),r=x+i32(p[size]),b=y+i32(p[size+1]);
        ensure(x>=0 && y>=0 && r>=0 && b>=0 && x<=level.w && r<=level.w &&
            y<=level.h && b<=level.h,"blit bounds");
        return std::array<int,4>{int(x),int(y),int(r),int(b)};
    };
    auto a=box(src.levels[from],copy?7:15,copy?10:18);
    auto b=box(dst.levels[to],copy?2:6,copy?10:9);
    account(4u*std::abs(b[2]-b[0])*std::abs(b[3]-b[1]));
    storage(src);storage(dst);
    gl.Disable(scissorTest);
    attachDraw(dst.texture,to,0);
#ifdef LAYER_PROFILE
    stats.render.target(dst.levels[to].w,dst.levels[to].h);
#endif
    attachRead(src.texture,from);
    gl.BlitFramebuffer(a[0],a[1],a[2],a[3],b[0],b[1],b[2],b[3],rgba,!copy && (p[0]&256)?linear:nearest);
    check("blit");
    pendingGpu=true;
    dst.renderedArea(to,{u32(std::min(b[0],b[2])),u32(std::min(b[1],b[3])),
                         u32(std::max(b[0],b[2])),u32(std::max(b[1],b[3]))});
}
} // namespace layer::gfx

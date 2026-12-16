#include "pipeline.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace layer::gfx {
namespace {
u64 name(unsigned type,u32 id){return (u64(type)<<32)|id;}
float value(u32 bits){
    float f=std::bit_cast<float>(bits);
    ensure(std::isfinite(f) && std::abs(f)<1000000.0f,"invalid viewport");
    return f;
}
} // namespace

Object& Batch::lookup(unsigned type,u32 id){
    auto key=name(type,id);
    auto& hit=cached(type,id);
    if(hit && hit->first==key)return hit->second;
    auto i=objects.find(key);
    if(i==objects.end() || !id)
        throw Error("unknown 3D object type "+std::to_string(type)+" handle "+std::to_string(id));
    hit=&*i;
    return i->second;
}

void Pipeline::discard(Batch& b){
    for(auto& [_,program]:b.programs)deleteProgram(program.id);
    for(auto& [key,obj]:b.objects){
        if(obj.native)gl.DeleteShader(obj.native);
        if((key>>32)==4)--shaderCount;
    }
    programCount-=unsigned(b.programs.size());
    objectCount-=unsigned(b.objects.size());
}
void Pipeline::remove(Batch& b,u32 type,u32 id){
    auto entry=b.objects.find(name(type,id));
    ensure(entry!=b.objects.end(),"destroy unknown object");
    if(type==4){
        for(auto i=b.programs.begin();i!=b.programs.end();){
            if((i->first>>32)==id || u32(i->first)==id){
                deleteProgram(i->second.id);
                i=b.programs.erase(i);
                --programCount;
            }else ++i;
        }
        if(entry->second.native)gl.DeleteShader(entry->second.native);
        --shaderCount;
    }
    b.cached(type,id)=nullptr;
    b.objects.erase(entry);
    --objectCount;
}

void Pipeline::setObject(Context& ctx,Batch& b,unsigned type,Words words){
    ensure(!words.empty() && words[0] && type>0 && type<=8,"bad 3D object");
    const u32 id=words[0];
    auto key=name(type,id);
    auto length=words.size();
    const bool extension=type==4 && length>=5 && (words[2]>>31);
    if(!extension){
        ensure(objectCount<8192 && !b.objects.contains(key),"3D object limit or duplicate");
        if(type==4)ensure(shaderCount<256,"shader limit");
    }
    if(type==4){
        ensure(length>5 && words[1]<2 && !words[4] && words[3]<=8192,"unsupported shader stage or stream output");
        // The initial offset is the total text size. Subsequent packets
        // carry an explicit byte offset and cannot overwrite completed text.
        if(!extension){
            ensure(words[2] && words[2]<=32768,"shader size");
            auto& o=b.objects[key];
            o.words.assign(words.begin(),words.begin()+5);
            ++objectCount;
            ++shaderCount;
        }
        auto& o=b.lookup(4,id);
        ensure(o.words[1]==words[1] && (!extension || (words[2]&0x7fffffff)==o.source.size()) &&
               o.source.size()<o.words[2],"shader fragment offset");
        auto data=reinterpret_cast<const char*>(words.data()+5);
        size_t bytes=(words.size()-5)*4;
        ensure(bytes<=o.words[2]-o.source.size()+3,"oversized shader");
        o.source.append(data,std::min(bytes,o.words[2]-o.source.size()));
        if(trace && o.source.size()==o.words[2] && stats.batches<300)
            std::fprintf(stderr,"shader %u: %.16384s\n",id,o.source.c_str());
        return;
    }
    switch(type){
        case 1:ensure(length==11,"blend size");break;
        case 2:ensure(length>=2 && length<=16,"rasterizer size");break;
        case 3:ensure(length==5,"depth size");break;
        case 5:
            ensure(length<=65 && length%4==1,"vertex layout size");
            for(size_t j=1;j<length;j+=4)
                ensure(!words[j+1] && words[j+2]<16,"vertex binding");
            break;
        case 6:
            ensure(length==6,"sampler view size");
            access(ctx,words[1]);
            break;
        case 7:ensure(length==9,"sampler size");break;
        case 8:
            ensure(length==5 && words[3]==0 && words[4]==0,"surface range");
            ensure(access(ctx,words[1]).target,"surface type");
            break;
        default:throw Error("unsupported 3D object");
    }
    b.objects[key].words.assign(words.begin(),words.end());
    ++objectCount;
}

void Pipeline::account(size_t bytes){
    ensure(bytes<=traffic,"3D transfer budget");
    traffic-=bytes;
}

void Pipeline::submit(u32 id,std::span<const u8> input) try {
    auto it=contexts.find(id);
    ensure(it!=contexts.end() && !(input.size()&3) && input.size()<=512*1024,"invalid submit");
    ++stats.batches;
    // Snapshot once. The worker never resolves pointers from the wire.
    snapshot.resize(input.size()/4);
    for(size_t j=0;j<snapshot.size();++j)snapshot[j]=le32(input.data()+4*j);
    Words packet=snapshot;
    unsigned commands=0;
    budget=2u<<20;
    traffic=512u<<20;
    while(!packet.empty()){
        const unsigned op=u8(packet[0]),type=u8(packet[0]>>8),n=packet[0]>>16;
        // Large text runs (notably GNOME's touch keyboard) can use
        // thousands of small state changes in a single bounded buffer.
        ensure(++commands<=16384,"too many commands");
        ensure(n<packet.size(),"truncated 3D command");
        auto data=packet.subspan(1,n);
        if(trace && stats.batches<=180){
            std::fprintf(stderr,"3D %u: op=%u obj=%u n=%u",id,op,type,n);
            for(unsigned k=0;k<std::min(n,21u);++k)std::fprintf(stderr," %x",data[k]);
            std::fputc('\n',stderr);
        }
        try{command(it->second,op,type,data);}
        catch(const Error& e){
            throw Error(std::to_string(op)+"/"+std::to_string(type)+" "+e.what());
        }
        packet=packet.subspan(n+1);
    }
    // Many guest batches only define or bind state. Keep those on the CPU.
    if(pendingGpu){
        gl.Flush();
        pendingGpu=false;
    }
    check("batch");
}catch(const Error&){
    // A later malformed command may abort a batch that already drew.
    // Keep GL failures and cache invalidation in the originating request.
    if(pendingGpu){
        gl.Flush();
        pendingGpu=false;
        check("aborted batch");
    }
    throw;
}

void Pipeline::command(Context& ctx,unsigned op,unsigned type,Words p){
    auto& b=ctx.sessions.at(ctx.active);
    auto n=p.size();
    auto exact=[&](unsigned count){ensure(n==count,"packet size");};
    switch(op){
        case 0:break;
        case 1:setObject(ctx,b,type,p);break;
        case 2:
            exact(1);
            ensure(type>0 && type<b.state.size(),"bind object type");
            if(p[0])b.lookup(type,p[0]);
            b.state[type]=p[0];
            break;
        case 3:exact(1);remove(b,type,p[0]);break;
        case 4:
            exact(7);ensure(!p[0],"viewport slot");
            for(int i=0;i<6;++i)b.viewport[i]=value(p[1+i]);
            break;
        case 5:
            ensure(n>=2 && p[0]<=1 && n==2+p[0],"framebuffer count");
            if(p[1])b.lookup(8,p[1]);
            if(p[0] && p[2])b.lookup(8,p[2]);
            b.depth=p[1];b.color=p[0]?p[2]:0;
            break;
        case 6:
            ensure(n<=48 && !(n%3),"vertex buffers");
            b.vertices.fill({});
            for(size_t i=0;i<n;i+=3)
                b.vertices[i/3]={p[i+1],p[i],p[i+2]};
            break;
        case 7:exact(8);clear(ctx,b,p);break;
        case 8:
            ensure(n==12 || n==14,"draw size");
            draw(ctx,b,p);
            break;
        case 9:{
            ensure(n>=11,"inline transfer");
            auto& image=access(ctx,p[0]);
            Upload update{p[5],p[6],p[7],p[8],p[9],p[10],0,p[1],p[3],p[4]};
            inlineWrite(image,update,{reinterpret_cast<const u8*>(p.data()+11),(n-11)*4});
            break;
        }
        case 10:case 18:{
            ensure(n>=2 && p[1]<=16 && n-2<=16-p[1],"sampler slots");
            if(p[0]>=2 && std::all_of(p.begin()+2,p.end(),[](u32 x){return x==0;}))break;
            ensure(p[0]<2,"sampler stage");
            auto& stage=b.stages[p[0]];
            auto& slots=op==10?stage.views:stage.samplers;
            for(unsigned i=0;i<n-2;++i){
                if(p[i+2])b.lookup(op==10?6:7,p[i+2]);
                slots[p[1]+i]=p[i+2];
            }
            break;
        }
        case 11:
            ensure(n==1 || n==3,"index buffer");
            if(p[0]){
                ensure(n==3 && (p[1]==1 || p[1]==2 || p[1]==4),"index size");
                b.indices={p[2],p[1],p[0]};
            }else b.indices={};
            break;
        case 12:{
            ensure(n>=2 && p[0]<2 && !p[1] && n-2<=4*192,"uniform block");
            auto& v=b.stages[p[0]].uniforms;
            v.resize(n-2);
            if(!v.empty())std::memcpy(v.data(),p.data()+2,v.size()*4);
            break;
        }
        case 13:exact(1);b.stencil=p[0];break;
        case 14:
            exact(4);
            for(unsigned i=0;i<4;++i)b.blend[i]=std::bit_cast<float>(p[i]);
            break;
        case 15:
            exact(3);ensure(!p[0],"scissor slot");
            b.clip={u16(p[1]),p[1]>>16,u16(p[2]),p[2]>>16};
            b.clipped=true;
            break;
        case 16:exact(21);blit(ctx,p,false);break;
        case 17:exact(13);blit(ctx,p,true);break;
        case 22:
            exact(32);
            ensure(std::all_of(p.begin(),p.end(),[](u32 x){return x==UINT32_MAX;}),
                   "polygon stipple");
            break;
        case 23:
            exact(32);
            ensure(std::all_of(p.begin(),p.end(),[](u32 x){return !x;}),"user clip planes");
            break;
        case 24:exact(1);break; // single sample
        case 28:
            exact(1);ensure(ctx.sessions.contains(p[0]),"unknown subcontext");
            ctx.active=p[0];break;
        case 29:
            exact(1);ensure(p[0] && sessions<128 && ctx.sessions.try_emplace(p[0]).second,"new subcontext");
            ++sessions;break;
        case 30:
            exact(1);ensure(p[0] && ctx.sessions.contains(p[0]),"missing subcontext");
            discard(ctx.sessions.at(p[0]));
            ctx.sessions.erase(p[0]);--sessions;
            if(ctx.active==p[0])ctx.active=0;
            break;
        case 31:
            exact(2);
            if(!p[0] && p[1]>=2)break;
            ensure(p[1]<2,"shader stage");
            if(p[0])ensure(b.lookup(4,p[0]).words[1]==p[1],"shader type");
            b.stages[p[1]].program=p[0];
            break;
        case 33:exact(1);ensure(p[0]<=1,"sample count");break;
        case 41:break; // diagnostic flags have no effect on the host
        default:throw Error("unsupported 3D command");
    }
}
} // namespace layer::gfx

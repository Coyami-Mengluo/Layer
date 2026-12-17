#include "gpu.h"
#include "display.h"
#include <algorithm>
#include <array>
#include <cstring>

namespace layer {
namespace {
constexpr unsigned doorbell=0x100,irqRegister=0x200,config=0x300;
constexpr u8 ready=4,featuresOk=8,needsReset=64,failed=128;
bool inside(std::span<const u8> ram,u64 at,u64 n){
    return at<=ram.size() && n<=ram.size()-at;
}
void capability(u8* c,u8 next,u8 type,u32 at,u32 size){
    c[0]=9;c[1]=next;c[2]=type==2?20:16;c[3]=type;
    put32(c+8,at);put32(c+12,size);
}
} // namespace

void VirtGpu::attach(Display& display,bool accelerated) {
    if(!display.active()) throw Error("虚拟显卡需要启用屏幕");
    if(accelerated)scene=std::make_unique<gfx::Scene>();
    output=&display;
}

u32 VirtGpu::pciRead(u8 reg) const {
    if(!output || reg>252)return ~0u;
    u8 cfg[256]{};
    put32(cfg,0x10501af4);
    put16(cfg+4,command);
    put16(cfg+6,0x10|(isr?8:0));
    put32(cfg+8,0x03800001);
    put32(cfg+16,bar);
    put32(cfg+0x2c,0x00101af4);
    cfg[0x34]=0x40;cfg[0x3c]=line;cfg[0x3d]=1;
    capability(cfg+0x40,0x50,1,0,56);
    capability(cfg+0x50,0x64,2,doorbell,4);
    put32(cfg+0x60,2);
    capability(cfg+0x64,0x74,3,irqRegister,1);
    capability(cfg+0x74,0,4,config,16);
    return le32(cfg+reg);
}

void VirtGpu::pciWrite(u8 reg,u32 mask,u32 value) {
    auto merge=[&](u32 old) {return (old&~mask)|(value&mask);};
    if(reg==4)command=u16(merge(command)&0x406);
    if(reg==0x10)bar=merge(bar)&~4095u;
    if(reg==0x3c){
        u8 pin=u8(merge(line));
        if(pin==14 || (pin>=9 && pin<=11))line=pin;
    }
}

u64 VirtGpu::load(u32 address,int width) const {
    if(!mapped(address)||width<1||width>8)return ~0ULL;
    unsigned off=address-bar;
    if(off==irqRegister){u8 v=isr;isr=0;return v;}
    u8 data[64]{};
    if(off>=config && off<config+16){
        off-=config;
        put32(data+8,1); // single scanout
        put32(data+12,scene?1:0);
    } else if(off<56){
        put32(data,deviceBank);put32(data+4,deviceBank==0?features():deviceBank==1?1u:0u);
        put32(data+8,driverBank);
        if(driverBank<2)put32(data+12,accepted[driverBank]);
        put16(data+16,0xffff);put16(data+18,2);
        data[20]=status;
        put16(data+22,select);
        if(select<2){
            const auto& q=rings[select];
            put16(data+24,q.size);put16(data+26,0xffff);
            put16(data+28,q.enabled);put16(data+30,select);
            put64(data+32,q.desc);put64(data+40,q.available);put64(data+48,q.used);
        }
    } else return 0;
    u64 result=0;
    std::memcpy(&result,data+off,width);
    return result;
}

void VirtGpu::reset(){
    disableScanout();
    if(scene)scene->reset();
    for(auto& slot:pending)slot.work.reset();
    first=waiting=0;
    rings[0]=rings[1]=Ring{};
    select=status=isr=0;
    deviceBank=driverBank=accepted[0]=accepted[1]=0;
    objects.clear();allocated=selected=cursor=0;
    cursorX=cursorY=hotX=hotY=0;
    region={};
}

void VirtGpu::store(u32 address,int width,u64 v,std::span<u8> ram) {
    if(!mapped(address)||width<1||width>8)return;
    unsigned off=address-bar;
    if(off==doorbell || off==doorbell+2) {
        if((command&4) && (status&(ready|featuresOk|needsReset|failed))==(ready|featuresOk)
            && u16(v)<2)notify(u16(v),ram);
        return;
    }
    if(off==0 && width==4)deviceBank=u32(v);
    else if(off==8 && width==4)driverBank=u32(v);
    else if(off==12 && width==4 && driverBank<2 && !(status&featuresOk))
        accepted[driverBank]=u32(v);
    else if(off==20 && width==1){
        if(!u8(v)){reset();return;}
        status=u8(v)|(status&needsReset);
        if((status&featuresOk) && ((accepted[0]&~features()) || accepted[1]!=1))status&=~featuresOk;
    }else if(off==22 && width==2)select=u16(v);
    else if(select<2){
        auto& q=rings[select];
        if(q.enabled)return;
        if(off==24 && width==2 && v && v<=slots && !(v&(v-1)))q.size=u16(v);
        if(off==28 && width==2 && v==1)q.enabled=true;
        if(off>=32 && off<56){
            auto& dest=off<40?q.desc:off<48?q.available:q.used;
            if(width==8 && !(off&7))dest=v;
            else if(width==4 && !(off&3)){
                unsigned shift=(off&4)*8;
                dest=(dest&~(0xffffffffULL<<shift))|(u64(u32(v))<<shift);
            }
        }
    }
}

void VirtGpu::notify(unsigned which,std::span<u8> ram){
    auto& q=rings[which];
    auto invalid=[&]{status|=needsReset;isr|=2;++rejected;};
    if(!q.enabled)return;
    auto phys=[&](u64 a,u64 n,u64& out){
        if(a<ramBase)return false;
        out=a-ramBase;
        return inside(ram,out,n);
    };
    u64 descOff=0,availOff=0,usedOff=0;
    if(!q.size || q.size>slots || (q.size&(q.size-1)) || (q.desc&15) || (q.available&1) ||
       (q.used&3) || !phys(q.desc,16*q.size,descOff) || !phys(q.available,4+2*q.size,availOff) ||
       !phys(q.used,4+8*q.size,usedOff))return invalid();
    auto* available=ram.data()+availOff;
    unsigned count=u16(le16(available+2)-q.read);
    if(!count)return;
    const bool defer=!which && count==1 && scene && (accepted[0]&virgl);
    // A grouped drain executes on the EGL owner and may access DMA or
    // dependent resources. Complete prior replies on the bus before it.
    if(waiting)poll(ram,!defer || waiting==pending.size());
    if(count+u16(q.read-q.written)>q.size)return invalid();
    auto drain=[&]{
        Bytes packet;
        while(count--){
            u16 head=le16(available+4+(q.read%q.size)*2);
            if(!submit(which==1,q,head,ram,packet,defer))return invalid();
            ++q.read;
        }
    };
    // The bus is held throughout. Keep descriptor fetch, DMA, fence reply
    // and used-ring publication in order, even when guest buffers alias.
    // Only a multi-request VirGL control kick can amortize an EGL handoff.
    if(!which && count>1 && scene && (accepted[0]&virgl)){
#ifdef LAYER_PROFILE
        ++control.grouped;
        profile::Timer timer{control.groupNs};
#endif
        scene->drain(drain);
    }
    else drain();
}

void VirtGpu::complete(Ring& q,u16 head,u32 bytes,std::span<u8> ram){
    auto* used=ram.data()+(q.used-ramBase);
    auto* dest=used+4+(q.written%q.size)*8;
    put32(dest,head);put32(dest+4,bytes);
    put16(used+2,++q.written);
    if(!(le16(ram.data()+(q.available-ramBase))&1))isr|=1;
}

// Only the bus owner accesses guest RAM. No request is acknowledged on
// enqueue. A malformed submit gets the same error as a synchronous call.
bool VirtGpu::poll(std::span<u8> ram,bool wait){
    bool published=false;
    while(waiting){
        auto& slot=pending[first];
        if(!slot.work->done.load(std::memory_order_acquire)){
            if(!wait)break;
#ifdef LAYER_PROFILE
            ++control.waits;
            profile::Timer timer{control.waitNs};
#endif
            scene->wait(*slot.work);
        }
        auto& q=rings[0];
        if(q.used<ramBase || q.available<ramBase ||
           !inside(ram,q.used-ramBase,4+8*q.size) || !inside(ram,q.available-ramBase,4+2*q.size))
            throw Error("3D completion ring bounds");
        u8 reply[24]{};
        if(!slot.work->ok)++rejected;
        put32(reply,slot.work->ok?0x1100:0x1205);
        unsigned sent=0;
        for(auto dest:slot.replies){
            if(!dest.length || dest.length>24-sent || !inside(ram,dest.address,dest.length))
                throw Error("3D completion bounds");
            std::memcpy(ram.data()+dest.address,reply+sent,dest.length);
            sent+=dest.length;
            if(sent==24)break;
        }
        complete(q,slot.head,sent,ram);
        slot.work.reset();
        first=(first+1)%pending.size();
        --waiting;
        published=true;
    }
    return published;
}

// Single, unfenced requests only. Higher mip levels, oversized uploads
// and readbacks take the original synchronous path. Copy the actual rows
// without carrying guest addresses, padding or scatter lists to EGL.
std::shared_ptr<gfx::Work> VirtGpu::snapshot(const Bytes& packet,std::span<const u8> ram){
    auto* p=packet.data();
    if(packet.size()<32 || le32(p+4))return {};
    u32 op=le32(p);
    if(op==0x207){
        auto size=le32(p+24);
        if(!size || size%4 || size>packet.size()-32)return {};
        auto job=std::make_shared<gfx::Work>();
        job->id=le32(p+16);
        job->data.assign(p+32,p+32+size);
        return job;
    }
    if((op!=0x205 && op!=0x105) || packet.size()<(op==0x205?72u:56u))return {};
    const bool three=op==0x205;
    auto id=le32(p+(three?56:48));
    auto it=objects.find(id);
    if(it==objects.end() || !it->second.uploadBytes)return {};
    auto& image=it->second;
    if(three && (le32(p+32) || le32(p+44)!=1 || le32(p+60)))return {};
    Rect rect{le32(p+24),le32(p+28),le32(p+(three?36:32)),le32(p+(three?40:36))};
    if(!image.fits(rect))return {};
    u64 bytes=u64(rect.w)*image.uploadBytes;
    u64 stride=three?le32(p+64):0;
    if(!stride)stride=u64(image.w)*image.uploadBytes;
    u64 offset=le64(p+(three?48:40));
    if(bytes>packetLimit/rect.h || stride<bytes || offset>byteLimit)return {};
    auto job=std::make_shared<gfx::Work>();
    job->upload=true;
    job->id=id;
    job->box={rect.x,rect.y,0,rect.w,rect.h,1,0,0,u32(bytes),0};
    job->data.resize(bytes*rect.h);
    size_t index=0;
    u64 base=0;
    for(unsigned y=0;y<rect.h;++y){
        u64 at=offset+stride*y,copied=0;
        while(copied<bytes){
            while(index<image.pages.size() && at-base>=image.pages[index].length)
                base+=image.pages[index++].length;
            if(index==image.pages.size())return {};
            auto part=image.pages[index];
            if(!inside(ram,part.address,part.length))return {};
            auto take=std::min<u64>(bytes-copied,part.length-(at-base));
            std::memcpy(job->data.data()+y*bytes+copied,ram.data()+part.address+(at-base),take);
            at+=take;copied+=take;
        }
    }
    return job;
}

// Snapshot the complete descriptor chain and input packet before responding.
// Rings are untrusted. Re-read neither descriptor lengths nor destinations
// after writing a response, even if the guest aliases ring memory.
bool VirtGpu::submit(bool pointer,Ring& q,u16 head,std::span<u8> ram,Bytes& packet,bool defer){
    const u16 request=head;
    std::array<Segment,slots> dest;
    std::array<bool,slots> seen{};
    unsigned buffers=0;
    u64 room=0;
    packet.clear();
    for(;;){
        if(head>=q.size || seen[head])return false;
        seen[head]=true;
        auto* d=ram.data()+(q.desc-ramBase)+16*head;
        u64 addr=le64(d);
        u32 n=le32(d+8);
        u16 flags=le16(d+12);
        if((flags&~3u) || addr<ramBase || !inside(ram,addr-ramBase,n))return false;
        u64 off=addr-ramBase;
        if(flags&2){
            dest[buffers++]={off,n};
            room+=n;
        }else{
            if(buffers || n>packetLimit-packet.size())return false;
            packet.insert(packet.end(),ram.data()+off,ram.data()+off+n);
        }
        if(!(flags&1))break;
        head=le16(d+14);
    }
    if(packet.size()<24 || (!pointer && room<24))return false;
#ifdef LAYER_PROFILE
    const u32 opcode=le32(packet.data());
    const bool fenced=!pointer && (le32(packet.data()+4)&1);
    control.submits+=opcode==0x207;
    control.transfers+=opcode==0x105 || opcode==0x205;
    control.fenced+=fenced;
    // A fence in a grouped kick runs inside the group timer. Count
    // only standalone fence waits here so the two costs are disjoint.
    const u64 startNs=fenced && defer?profile::now():0;
#endif
    if(defer){
        if(auto work=snapshot(packet,ram)){
            auto& slot=pending[(first+waiting)%pending.size()];
            unsigned left=24,num=0;
            for(unsigned i=0;i<buffers && left;++i){
                unsigned n=std::min(left,dest[i].length);
                if(n)slot.replies[num++]={dest[i].address,n};
                left-=n;
            }
            if(left)return false;
            slot.head=request;
            scene->enqueue(work);
            slot.work=std::move(work);
            ++waiting;++submitted;
            return true;
        }
        if(waiting)poll(ram,true);
    }
    Bytes answer=execute(packet,pointer,ram);
#ifdef LAYER_PROFILE
    if(startNs)control.fenceNs+=profile::now()-startNs;
#endif
    if(answer.size()>room)return false;
    u32 bytes=0;
    for(unsigned i=0;i<buffers && bytes<answer.size();++i){
        auto n=std::min<size_t>(dest[i].length,answer.size()-bytes);
        std::memcpy(ram.data()+dest[i].address,answer.data()+bytes,n);
        bytes+=u32(n);
    }
    complete(q,request,bytes,ram);
    return true;
}

u32 VirtGpu::mmioRead(u32 offset,unsigned size) const {
    if(offset==0)return 0x74726976; // "virt"
    if(offset==4)return 2;          // VirtIO MMIO v2
    if(offset==8)return output?16u:0u; // Device ID 16 = GPU
    if(offset==12)return 0x5259414c;   // "LAYR"
    if(!output)return 0;
    if(offset>=0x100 && offset<0x110 && size<=4){
        u8 cfg[16]{};
        put32(cfg+8,1); // single scanout
        put32(cfg+12,scene?1u:0u);
        u32 v=0;
        std::memcpy(&v,cfg+(offset-0x100),std::min<unsigned>(size,0x110-offset));
        return v;
    }
    switch(offset){
        case 0x10:return deviceBank==0?features():deviceBank==1?1u:0u;
        case 0x34:return select<2?slots:0u;
        case 0x44:return select<2 && rings[select].enabled?1u:0u;
        case 0x60:return isr;
        case 0x70:return status;
        case 0xb0:
        case 0xb4:return 0xffffffffu; // VirtIO MMIO spec: SHM region does not exist
        case 0xfc:return 0;
        default:return 0;
    }
}

void VirtGpu::mmioWrite(u32 offset,unsigned size,u32 value,std::span<u8> ram){
    if(!output || size!=4)return;
    switch(offset){
        case 0x14:deviceBank=value;break;
        case 0x20:
            if(driverBank<2 && !(status&featuresOk))accepted[driverBank]=value;
            break;
        case 0x24:driverBank=value;break;
        case 0x30:select=u16(value);break;
        case 0x38:
            if(select<2 && !rings[select].enabled && value && value<=slots && !(value&(value-1)))
                rings[select].size=u16(value);
            break;
        case 0x44:
            if(select<2 && !rings[select].enabled && value==1)rings[select].enabled=true;
            break;
        case 0x50:
            if((status&(ready|featuresOk|needsReset|failed))==(ready|featuresOk) && value<2)
                notify(value,ram);
            break;
        case 0x64:isr&=u8(~value);break;
        case 0x70:
            if(!value){reset();return;}
            status=u8(value)|(status&needsReset);
            if((status&featuresOk) && ((accepted[0]&~features()) || accepted[1]!=1))
                status&=~featuresOk;
            break;
        default:
            if(select<2 && !rings[select].enabled && offset>=0x80 && offset<=0xa4 && !(offset&11)){
                auto& q=rings[select];
                u64& dest=offset<0x90?q.desc:offset<0xa0?q.available:q.used;
                unsigned shift=(offset&4)*8;
                dest=(dest&~(0xffffffffULL<<shift))|(u64(value)<<shift);
            }
            break;
    }
}
} // namespace layer

#include "translate.h"
#include <new>

namespace layer {
namespace {
using Op=Translator::Op;
bool updates(const Op& t){
    return (t.kind>=Op::Binary && t.kind<=Op::TestBitsMem) ||
        t.kind==Op::IncDec || t.kind==Op::IncMem || t.kind==Op::Negate ||
        (t.kind>=Op::Immediate && t.kind<=Op::TestBits);
}
bool supported(Translator::Node& n){
    auto& t=n.insn;
    switch(t.kind){
        case Op::XmmLoad:case Op::XmmStore:
            n.memory=!t.big;
            n.write=n.memory && t.kind==Op::XmmStore;
            t.width=16;
            return true;
        case Op::XmmXor:case Op::XmmEqual:case Op::XmmMin:case Op::XmmMask:
            t.width=16;return true;
        case Op::IncDec:case Op::IncMem:
            n.preserveCarry=true;
            n.memory=n.write=t.kind==Op::IncMem;
            return true;
        case Op::Indirect:
            if(!t.big && t.fn==2)return false;
            t.width=8;n.stack=n.write=t.fn==2;n.memory=n.stack || !t.big;return true;
        case Op::PushReg:case Op::Call:case Op::Return:case Op::PopReg:
            t.width=8;n.stack=n.memory=true;
            n.write=t.kind==Op::PushReg || t.kind==Op::Call;
            return true;
        case Op::Store:case Op::StoreLiteral:
            n.write=true;
            [[fallthrough]];
        case Op::Load:case Op::TestMem:case Op::TestBitsMem:
            n.memory=true;return true;
        case Op::BinaryToMem:case Op::ImmediateMem:
            n.write=t.fn!=7;
            [[fallthrough]];
        case Op::BinaryFromMem:
            n.memory=true;
            [[fallthrough]];
        case Op::Binary:case Op::Immediate:
            n.consumesCarry=t.fn==2 || t.fn==3;
            return !n.consumesCarry || t.width>=4;
        case Op::MoveIf:case Op::SetIf:
            n.memory=!t.big;
            n.write=n.memory && t.kind==Op::SetIf;
            return true;
        case Op::Extend:
            n.memory=!(t.fn&1);return true;
        case Op::Shift:
            return t.width>=4 && t.value>0 && unsigned(t.value)<8u*t.width &&
                (t.fn<2 || t.fn==4 || t.fn==5 || t.fn==7);
        case Op::Invert:case Op::ByteSwap:case Op::Negate:
        case Op::Mov:case Op::Lea:case Op::Test:case Op::TestBits:
        case Op::Literal:case Op::Nop:case Op::Jump:case Op::Cond:return true;
        default:return false;
    }
}

// Indirect calls into runtime-generated code do not carry compiler-generated
// type metadata. Keep all access validation and the rest of the VM instrumented.
#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
u32 enter(const u8* target,Registers* file,const FastPage* pages,u64 token){
    using Function=u32(*)(Registers*,const FastPage*,u64);
    return reinterpret_cast<Function>(const_cast<u8*>(target))(file,pages,token);
}
} // namespace

bool Translator::Plan::decode(unsigned available){
    while(count<limit && length+15<=available && length+12<=maxBytes){
        auto& node=nodes[count];
        const auto* p=source.data()+length;
        auto& t=node.insn;
        t.parse(p,le64(p),false);
        if(!t.length || !supported(node))break;
        vectors|=t.width==16;
        node.at=length;
        length+=t.length;
        ++count;
        if(t.kind==Op::Cond && t.value>0 && t.value<128){
            node.branchMask=node.conditionMask();
            continue;
        }
        if(t.kind==Op::Return || t.kind==Op::Indirect){
            condition=18;
            break;
        }
        if(t.kind==Op::Cond || t.kind==Op::Jump || t.kind==Op::Call){
            condition=t.kind==Op::Cond?t.fn+1:17;
            jump=t.value;
            break;
        }
    }
    // Only elide overwritten flags. A failed load/store exits before the
    // faulting instruction, so the preceding state must be materialized there.
    bool needed=true;
    for(unsigned i=count;i--;){
        auto& n=nodes[i];
        if(updates(n.insn)){
            n.flags=needed;
            // INC/DEC preserve CF. Match the interpreter's deterministic AF
            // choice for shifts, even when the ISA leaves that bit undefined.
            needed=needed && (n.preserveCarry || n.insn.kind==Op::Shift);
        }
        if(n.memory || n.branchMask || n.consumesCarry ||
            n.insn.kind==Op::MoveIf || n.insn.kind==Op::SetIf)needed=true;
    }
    // One range check can cover an uninterrupted save or restore sequence.
    // Do not group a write to RSP or a push that observes the changed RSP.
    for(unsigned i=0;i<count;){
        auto& head=nodes[i];
        unsigned j=i+1;
        auto kind=head.insn.kind;
        if((kind==Op::PushReg || kind==Op::PopReg) && head.insn.a!=SP){
            while(j<count && nodes[j].insn.kind==kind && nodes[j].insn.a!=SP)++j;
            for(unsigned k=i;k<j;++k){nodes[k].span=j-i;nodes[k].part=k-i;}
        }
        i=j;
    }
    return count>=2;
}

bool Translator::compile(LongCpu& c,BlockCache& owner,BlockCache::Entry& e){
    Plan p;
    p.shared=c.group!=nullptr;
    unsigned addr=c.ip&4095;
    unsigned available=std::min<unsigned>(4096-addr,p.source.size());
    auto* src=c.code+addr;
    if(!c.gate)std::memcpy(p.source.data(),src,available);
    else {
        unsigned i=0;
        for(;i+8<=available;i+=8)put64(p.source.data()+i,LongCpu::sharedRead(src+i,8));
        for(;i<available;++i)p.source[i]=u8(LongCpu::sharedRead(src+i,1));
    }
    // Another core could have touched the first word since the lookup.
    if(le64(p.source.data())!=e.key || !p.decode(available))return false;
    Buffer out;
    // Keeping the immutable guest bytes right before the entry gives each
    // lookup a cheap exact content check, including self-modified code.
    unsigned base=(p.length+15)&~15u;
    std::fill_n(out.bytes.data(),base,0);
    std::memcpy(out.bytes.data()+base-p.length,p.source.data(),p.length);
    out.used=base;
#if defined(__x86_64__) || defined(_M_X64)
    if(!x64(p,out))return false;
#elif defined(__aarch64__)
    if(!a64(p,out))return false;
#else
    return false;
#endif
    if(!out.good || out.used<=base)return false;
    auto blob=owner.arena.publish(out.bytes.data(),out.used);
    if(blob==UINT64_MAX){
        owner.stats.unavailable=true;
        c.unavailable=true;
        return false;
    }
    u8 type=p.condition|(p.vectors?BlockCache::Entry::vectorBit:0);
    e={blob+base,le64(p.source.data()),p.jump,u8(p.length),u8(p.count),type,0};
    ++owner.stats.compiled;
    return true;
}

unsigned BlockCache::execute(LongCpu& c,unsigned budget){
    // These blocks relocate, including RIP-relative operands. Match code
    // across address spaces but always validate every byte before calling.
    unsigned offset=c.ip&4095;
    if(offset>4096-15)return 0;
    auto* input=c.code+offset;
    u64 key=c.gate?LongCpu::sharedRead(input,8):le64(input);
    // A two-way set keeps colliding loops from evicting each other on
    // every branch. Check the preferred slot first to keep the hot lookup
    // cheap. No counters or writes are needed for a ready block hit.
    unsigned slot=((key^(key>>31)^(u64(offset)<<16))*0x9e3779b97f4a7c15ULL)>>48;
    auto* hit=&blocks[slot];
    if(hit->key!=key){
        auto* other=&blocks[slot^1];
        if(other->key!=key){
            if(hit->code && !arena.expired(hit->code) && !other->code)
                hit=other;
            else if(hit->code && other->code && hit->code>other->code)
                hit=other;
            else if(!hit->code && !other->code && hit->heat>other->heat && other->heat!=255)
                hit=other;
            *hit={};hit->key=key;hit->heat=1;return 0;
        }
        hit=other;
    }
    auto& e=*hit;
    if(e.code && arena.expired(e.code)){
        e.code=0;
        e.heat=64;
    }
    if(!e.code){
        if(e.heat==255 || ++e.heat<96)return 0;
        if(!Translator::compile(c,*this,e)){e.heat=255;return 0;}
    }
    if(e.count>budget || offset+e.length>4096)return 0;
    // CR0.TS may change without invalidating the code page. Leave delivery
    // of the device-not-available exception to the precise interpreter.
    if((e.condition&Entry::vectorBit) && (c.cr0&8))return 0;
    unsigned condition=e.condition&~Entry::vectorBit;
    if(!arena.ready(e.code)){
        if(++e.heat<32)return 0;
        if(!arena.seal()){c.unavailable=true;stats.unavailable=true;return 0;}
    }
    const auto* address=arena.entry(e.code);
    auto* expected=address-e.length;
    bool valid=true;
    // The lookup already checked the first word. The final word can
    // overlap it and is still wholly inside the guest page.
    if(e.length>8){
        auto word=[&](unsigned i){
            return (c.gate?LongCpu::sharedRead(input+i,8):le64(input+i))==le64(expected+i);
        };
        unsigned last=e.length-8;
        for(unsigned i=8;i<last;i+=8){
            if(!word(i)){valid=false;break;}
        }
        valid=valid && word(last);
    }
    if(!valid){
        e.code=0;e.heat=1;return 0;
    }
    const u32 result=enter(address,&c,c.fast.data(),c.stamp|unsigned(bool(c.cs&3)));
    const unsigned done=result&127;
    const bool branch=result&Translator::taken;
    ++stats.entries;
    stats.instructions+=done;
    if(!branch && done!=e.count)++stats.misses;
    if(!done)return 0;
    c.flags=(c.flags&~u64(mathFlags))|((result>>16)&mathFlags);
    if(branch || done!=e.count || condition!=18){
        c.ip+=u8(result>>8);
        if(!branch && done==e.count && condition && (condition==17 || c.test(condition-1)))
            c.ip+=i64(e.jump);
    }
    c.entering=branch || done==e.count;
    return done;
}

void LongCpu::enableTranslation(){
    if(!bus.translateBlocks || blocks || unavailable)return;
    blocks.reset(new(std::nothrow)BlockCache);
    if(!blocks)unavailable=true;
}

unsigned LongCpu::accelerate(unsigned budget){
    if(!entering || budget<2 || unavailable || compat32 || !(cr0&0x80000000) ||
        (flags&TF) || repeats || codeTag!=((ip&~4095ULL)|(cs&3)))return 0;
    unsigned total=0;
    do{
        unsigned n=blocks->execute(*this,budget);
        if(!n){entering=false;break;}
        total+=n;
        budget-=n;
    }while(budget>=Translator::limit && entering && codeTag==((ip&~4095ULL)|(cs&3)) &&
        !unavailable && (!gate || gate->load(std::memory_order_relaxed)<busRequest));
    return total;
}

TranslationStats Machine::translationStats() const{
    TranslationStats t{};
    if(longCpu)t=longCpu->translationStats();
    if(cluster)for(unsigned i=1;i<cluster->count;++i){
        if(!cluster->cores[i])continue;
        auto s=cluster->cores[i]->translationStats();
        t.instructions+=s.instructions;t.entries+=s.entries;
        t.compiled+=s.compiled;t.misses+=s.misses;t.unavailable|=s.unavailable;
    }
    return t;
}
} // namespace layer

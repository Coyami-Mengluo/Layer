#include "translate.h"
#include <new>

namespace layer {
namespace {
using Op=Translator::Op;
unsigned writtenFlags(const Op& t){
    if(t.kind==Op::IncDec || t.kind==Op::IncMem)return mathFlags&~CF;
    if(t.kind==Op::Multiply)return CF|OF;
    if(t.kind==Op::BitScan)return ZF;
    if(t.kind==Op::Shift)return t.fn<2?CF|OF:mathFlags&~AF;
    if((t.kind>=Op::Binary && t.kind<=Op::TestBitsMem) || t.kind==Op::Negate ||
       t.kind==Op::LockedAdd || t.kind==Op::LockedCompare ||
       (t.kind>=Op::Immediate && t.kind<=Op::TestBits))return mathFlags;
    return 0;
}
bool supported(Translator::Node& n){
    auto& t=n.insn;
    switch(t.kind){
        case Op::Exchange:case Op::LockedAdd:case Op::LockedCompare:
            n.atomic=n.memory=n.write=true;
            return t.width==4 || t.width==8;
        case Op::BitScan:case Op::Multiply:case Op::XmmFloat:case Op::XmmHalf:
            n.memory=!t.big;
            n.write=n.memory && t.kind==Op::XmmHalf && (t.fn&1);
            return true;
        case Op::XmmLoad:case Op::XmmStore:
            n.memory=!t.big;
            n.write=n.memory && t.kind==Op::XmmStore;
            t.width=16;
            return true;
        case Op::XmmPacked:case Op::XmmGprLoad:case Op::XmmGprStore:
        case Op::XmmLowLoad:case Op::XmmLowStore:
            n.memory=!t.big;
            n.write=n.memory && (t.kind==Op::XmmGprStore || t.kind==Op::XmmLowStore);
            return true;
        case Op::XmmShift:case Op::XmmMask:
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
            return t.width>=4 && (t.value<0 || (t.value>0 && unsigned(t.value)<8u*t.width)) &&
                (t.fn<2 || t.fn==4 || t.fn==5 || t.fn==7);
        case Op::Invert:case Op::ByteSwap:case Op::Negate:
        case Op::Mov:case Op::Lea:case Op::Test:case Op::TestBits:
        case Op::Literal:case Op::Nop:case Op::Jump:case Op::Cond:return true;
        default:return false;
    }
}

// Only these operations leave the host memory pointer usable by their
// successor. Do not share a translation across a branch, an atomic, a
// privilege change or a write to a base/index (including AH..BH).
bool adjacent(const Translator::Node& n){
    auto& t=n.insn;
    return n.memory && t.b!=17 && (t.vectorOp() || t.kind==Op::Load ||
           t.kind==Op::Extend || t.kind==Op::Store || t.kind==Op::StoreLiteral);
}

void groupAccesses(Translator::Plan& p){
    for(unsigned i=0;i+1<p.count;){
        auto& first=p.nodes[i];
        if(!adjacent(first)){++i;continue;}
        auto& base=first.insn;
        i64 low=base.disp,high=base.disp;
        unsigned j=i+1;
        for(;j<p.count;++j){
            auto& prev=p.nodes[j-1];
            auto& op=prev.insn;
            if(op.kind==Op::Load || op.kind==Op::Extend){
                unsigned written=op.kind==Op::Extend?op.a:prev.offset(op.a)/8;
                if(written==base.b || written==base.index)break;
            }
            auto& next=p.nodes[j];
            auto& t=next.insn;
            if(!adjacent(next) || next.write!=first.write || t.width!=base.width ||
               t.b!=base.b || t.index!=base.index || t.scale!=base.scale ||
               t.segment!=base.segment)break;
            i64 delta=i64(t.disp)-op.disp;
            auto lo=std::min(low,i64(t.disp)),hi=std::max(high,i64(t.disp));
            // Equal alignment also makes each ordered SMP access legal.
            // Keep the window small to avoid frequent page-end fallbacks.
            if(delta%t.width || hi-lo+t.width>512)break;
            low=lo;high=hi;
            next.continuation=true;
            next.delta=i16(delta);
        }
        if(j>i+1){
            first.before=u16(base.disp-low);
            first.extent=u16(high-low+base.width);
        }
        i=j;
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
        t.parse(p,le64(p),false,true);
        if(!t.length || !supported(node))break;
        vectors|=t.vectorOp();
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
    groupAccesses(*this);
    // Compute liveness one bit at a time. ADC may need only the preceding
    // carry, while IMUL, INC and shifts leave some older bits observable.
    unsigned needed=mathFlags;
    for(unsigned i=count;i--;){
        auto& n=nodes[i];
        unsigned written=writtenFlags(n.insn);
        n.flags=needed&written;
        // A shift by CL with a masked count of zero preserves every flag.
        if(n.insn.kind!=Op::Shift || n.insn.value>=0)needed&=~written;
        if(n.consumesCarry)needed|=CF;
        if(n.insn.kind==Op::MoveIf || n.insn.kind==Op::SetIf){
            needed|=n.conditionMask();
            if(n.insn.fn>=12)needed|=OF;
        }
        // A failed guard exits before the instruction that could fault.
        if((n.memory && !n.continuation) || n.branchMask)needed=mathFlags;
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
    // Small linkage stubs often contain a single control transfer. They
    // still have a definite successor and can continue a translated chain.
    return count>=2 || (count==1 && condition);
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
    if(p.count==1 && p.length<=8){
        // The full instruction fits in the validated key. A relative jump
        // or JMP register needs neither an executable allocation nor an
        // indirect host call. Calls and memory operands retain all guards.
        auto& t=p.nodes[0].insn;
        if(t.kind==Op::Cond || t.kind==Op::Jump || (t.kind==Op::Indirect && t.big && t.fn==4)){
            e={0,e.key,t.kind==Op::Indirect?int(t.b):p.jump,u8(p.length),
               1,p.condition,BlockCache::Entry::direct};
            return true;
        }
    }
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
            else if(!hit->code && !other->code && hit->heat>other->heat && other->heat!=Entry::slow)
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
        if(e.heat!=Entry::direct){
            if(e.heat==Entry::slow || ++e.heat<96)return 0;
            if(!Translator::compile(c,*this,e)){e.heat=Entry::slow;return 0;}
        }
        if(e.heat==Entry::direct){
            if(!budget)return 0;
            if(e.condition==18)c.ip=c.q[e.jump];
            else {
                c.ip+=e.length;
                if(e.condition==17 || c.test(e.condition-1))c.ip+=i64(e.jump);
            }
            c.entering=true;
            return 1;
        }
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
    const u64 start=c.ip;
    const auto token=c.stamp|unsigned(bool(c.cs&3));
    unsigned total=0;
    do{
        const u32 result=enter(address,&c,c.fast.data(),token);
        const unsigned done=result&127;
        const bool branch=result&Translator::taken;
        ++stats.entries;
        stats.instructions+=done;
        if(!branch && done!=e.count)++stats.misses;
        if(!done){
            c.entering=false;
            break;
        }
        total+=done;
        c.flags=(c.flags&~u64(mathFlags))|((result>>16)&mathFlags);
        if(branch || done!=e.count || condition!=18){
            c.ip+=u8(result>>8);
            if(!branch && done==e.count && condition && (condition==17 || c.test(condition-1)))
                c.ip+=i64(e.jump);
        }
        c.entering=branch || done==e.count;
        // Re-enter a self-loop without another lookup only with exclusive
        // access to RAM. Stores to the executing physical page, MMIO and
        // page walks all side-exit. With another active CPU, always go
        // through the bus check and validate all source bytes again.
    }while(c.ip==start && !c.gate && c.entering && budget-total>=Translator::limit);
    return total;
}

void LongCpu::enableTranslation(){
    if(!bus.translateBlocks || blocks || unavailable)return;
    blocks.reset(new(std::nothrow)BlockCache);
    if(!blocks)unavailable=true;
}

// Calls, returns and jumps between shared libraries frequently leave the
// current page. Only chain across a cached *execute* translation at the
// current privilege and generation. On a miss the normal fetch performs
// the walk and can fault at the next IP, after the preceding block retired.
bool LongCpu::selectCodePage() {
    const u64 next = (ip & ~4095ULL) | (cs & 3);
    if (codeTag == next)
        return true;
    const u64 tag = ((ip >> 12) << 3) | ((cs & 3) ? 5u : 1u);
    const auto& t = pageSlot(tag);
    if (t.tag != tag || t.epoch != epoch || t.base > bus.ram.size() - 4096)
        return false;
    codeTag = next;
    code = bus.ram.data() + t.base;
    return true;
}

unsigned LongCpu::accelerate(unsigned budget){
    if(!entering || budget<2 || unavailable || compat32 || !(cr0&0x80000000) ||
        (flags&TF) || repeats || !selectCodePage())return 0;
    unsigned total=0;
    do{
        unsigned n=blocks->execute(*this,budget);
        if(!n){entering=false;break;}
        total+=n;
        budget-=n;
    }while(budget>=Translator::limit && entering && !unavailable &&
        (!gate || gate->load(std::memory_order_relaxed)<busRequest) && selectCodePage());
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

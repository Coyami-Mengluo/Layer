#include "translate.h"
#include <new>

namespace layer {
namespace {
using Op=Translator::Op;
static bool endbr(u64 key){
    // CET is not exposed. Match only ENDBR64 and ENDBR32, including
    // the last ModR/M byte. F3 0F 1E by itself is not an instruction.
    return (u32(key)&0xfeffffffu)==0xfa1e0ff3u;
}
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
               t.alignedMove()!=base.alignedMove() || t.unalignedMove()!=base.unalignedMove() ||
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

// A variable-length libc call is costly on very short traces. Use
// fixed-size chunks on ordinary RAM after checking the first eight
// bytes. The last chunk can overlap, but never crosses the checked span.
[[gnu::always_inline]] inline bool privateSuffix(const u8* input,const u8* expected,unsigned length){
    if(length<=16)return le64(input+length-8)==le64(expected+length-8);
    for(unsigned i=8;i+16<length;i+=16)
        if(std::memcmp(input+i,expected+i,16))return false;
    return !std::memcmp(input+length-16,expected+length-16,16);
}

// The first eight bytes have been checked. Walk aligned RAM words
// instead of rebuilding every unaligned word from two acquire loads.
// The first word can overlap the key; the final aligned word always
// fits in the checked guest page, even at the very end of RAM.
[[gnu::always_inline]] inline bool orderedSuffix(const u8* input,const u8* expected,unsigned length){
    unsigned i=8-unsigned(reinterpret_cast<uintptr_t>(input)&7);
    auto word=[&](unsigned at){
        return __atomic_load_n(reinterpret_cast<const u64*>(input+at),__ATOMIC_ACQUIRE);
    };
    for(;i+8<=length;i+=8)
        if(word(i)!=le64(expected+i))return false;
    if(i==length)return true;
    unsigned shift=(8-(length-i))*8;
    return (word(i)<<shift)==(le64(expected+length-8)&(~0ULL<<shift));
}

// Indirect calls into runtime-generated code do not carry compiler-generated
// type metadata. Keep all access validation and the rest of the VM instrumented.
#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
u64 enter(const u8* target,Registers* file,const FastPage* pages,u64 token,unsigned credit,NativeEdge* edge){
#if defined(__aarch64__)
    using Function=u64(*)(Registers*,const FastPage*,u64,unsigned,NativeEdge*);
    return reinterpret_cast<Function>(const_cast<u8*>(target))(file,pages,token,credit,edge);
#else
    (void)credit;(void)edge;
    using Function=u32(*)(Registers*,const FastPage*,u64);
    return reinterpret_cast<Function>(const_cast<u8*>(target))(file,pages,token);
#endif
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
        // Trace across nearby forward rel8 and rel32 jumps. The skipped
        // bytes remain part of the page-bounded source check but cannot
        // fault, retire or alter the decoder state. Keep standalone jump
        // stubs and concurrent dispatch at their original boundaries.
        if(!shared && t.kind==Op::Jump && (t.length==2 || t.length==5) && count>1 &&
           count<limit && t.value>0 && t.value<=32 &&
           length+t.value+15<=available && length+t.value+12<=maxBytes){
            length+=unsigned(t.value);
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
    return count>=2 || (count==1 && (condition || endbr(le64(source.data()))));
}

// Keep the large decoder and code generator out of a hot cache lookup.
[[gnu::noinline]] bool Translator::compile(LongCpu& c,BlockCache& owner,BlockCache::Entry& e){
    LAYER_SCOPE(c.meter,Compile);
    Plan p;
    p.shared=c.gate!=nullptr;
    const u8 mode=p.shared?BlockCache::Entry::sharedBit:0;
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
    if(le64(p.source.data())!=e.key)return false;
    if(!p.decode(available)){
#ifdef LAYER_CPU_PROFILE
        // Distinguish an unsupported first opcode from a one-op trace
        // below the admission threshold. Only used for negative entries.
        if(!p.count)e.condition|=1;
#endif
        return false;
    }
    if(p.count==1 && p.length<=8){
        // The full instruction fits in the validated key. A relative jump
        // or JMP register needs neither an executable allocation nor an
        // indirect host call. Calls and memory operands retain all guards.
        auto& t=p.nodes[0].insn;
        bool regJump=t.kind==Op::Indirect && t.big && t.fn==4;
#if defined(__aarch64__)
        // A register-indirect jump can now reach its destination in the
        // emitted tail, even for a one-instruction linkage stub.
        if(!p.shared)regJump=false;
#endif
        if(t.kind==Op::Cond || t.kind==Op::Jump || regJump){
            e={0,e.key,t.kind==Op::Indirect?int(t.b):p.jump,u8(p.length),
               1,u8(p.condition|mode),BlockCache::Entry::direct};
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
    u64 blob;
    {
        LAYER_SCOPE(c.meter,Arena);
        const auto before=owner.arena.retirement();
        blob=owner.arena.publish(out.bytes.data(),out.used);
        if(owner.turns && owner.arena.retirement()!=before)owner.turns->unlink();
    }
    if(blob==UINT64_MAX){
        owner.stats.unavailable=true;
        c.unavailable=true;
        return false;
    }
    u8 type=p.condition|mode|(p.vectors?BlockCache::Entry::vectorBit:0);
    if(out.edge)type|=BlockCache::Entry::edgeBit;
    e={blob+base,le64(p.source.data()),p.jump,u8(p.length),u8(p.count),type,0};
    ++owner.stats.compiled;
    return true;
}

// Keep the same frame across the dispatch loop. Otherwise ARM64 saves
// and restores two sets of callee-saved registers per short guest block.
[[gnu::always_inline]] const BlockCache::Entry* BlockCache::lookup(LongCpu& c,unsigned budget,Chain* chain){
    LAYER_SCOPE(c.meter,Lookup);
    LAYER_COUNT(c.meter,attempts++);
    // These blocks relocate, including RIP-relative operands. Match code
    // across address spaces but always validate every byte before calling.
    unsigned offset=c.ip&4095;
    if(offset>4096-15)return 0;
    auto* input=c.code+offset;
    u64 key=c.gate?LongCpu::sharedRead(input,8):le64(input);
    // A two-way set keeps colliding loops from evicting each other on
    // every branch. Check the preferred slot first to keep the hot lookup
    // cheap. No counters or writes are needed for a ready block hit.
    unsigned slot=unsigned(((key^(key>>31)^(u64(offset)<<16))*0x9e3779b97f4a7c15ULL)>>46)&slotMask;
    // dispatch() sets gate for the whole concurrent slice. Keep separate
    // warm entries for both modes; hash separation alone is not a guard.
    const u8 mode=c.gate?Entry::sharedBit:0;
    if(mode)slot^=0x8000;
    auto matches=[&](const Entry& e){
        return e.key==key && (e.condition&Entry::sharedBit)==mode;
    };
    auto* hit=&blocks[slot];
    if(!matches(*hit)){
        auto* other=&blocks[slot^1];
        if(!matches(*other)){
            if(hit->code && !arena.expired(hit->code) && !other->code)
                hit=other;
            else if(hit->code && other->code && hit->code>other->code)
                hit=other;
            else if(!hit->code && !other->code && hit->heat>other->heat && other->heat!=Entry::slow)
                hit=other;
            *hit={};hit->key=key;hit->condition=mode;
        }else hit=other;
    }
    auto& e=*hit;
    // Admit an ENDBR landing pad on first sight in rotation. A protected
    // hot predecessor is stronger evidence than a cold boot scan.
    if(e.code && arena.expired(e.code)){
        LAYER_COUNT(c.meter,expired++);
        e.code=0;
        e.heat=64;
    }
    if(!e.code){
        if(e.heat!=Entry::direct){
            if(e.heat==Entry::slow){
                LAYER_COUNT(c.meter,refused++);
                LAYER_COUNT(c.meter,rejects+=(e.condition&1));
                return 0;
            }
            unsigned threshold=96;
            if(c.bus.turnCacheActive){
                if(endbr(key))threshold=32;
                else if(chain && chain->hot)threshold=chain->prior?24:48;
            }
            if(++e.heat<threshold){LAYER_COUNT(c.meter,cold++);return 0;}
            if(chain)chain->clear(); // publishing can retire an arena page
            if(!Translator::compile(c,*this,e)){
                LAYER_COUNT(c.meter,refused++);
                LAYER_COUNT(c.meter,rejects+=(e.condition&1));
                e.heat=Entry::slow;return 0;
            }
        }
        if(e.heat==Entry::direct)return budget?&e:nullptr;
    }
    if(e.count>budget || offset+e.length>4096)return 0;
    // CR0.TS may change without invalidating the code page. Leave delivery
    // of the device-not-available exception to the precise interpreter.
    if((e.condition&Entry::vectorBit) && (c.cr0&8))return 0;
    if(!arena.ready(e.code)){
        if(++e.heat<32){LAYER_COUNT(c.meter,cold++);return 0;}
        LAYER_SCOPE(c.meter,Arena);
        LAYER_COUNT(c.meter,seals++);
        if(!arena.seal()){c.unavailable=true;stats.unavailable=true;return 0;}
    }
    const auto* address=arena.entry(e.code);
    auto* expected=address-e.length;
    if(e.length>8){
        LAYER_SCOPE(c.meter,Verify);
        LAYER_COUNT(c.meter,verified++);
        if(!(c.gate?orderedSuffix(input,expected,e.length):privateSuffix(input,expected,e.length))){
            LAYER_COUNT(c.meter,changed++);
            e.code=0;e.heat=1;return 0;
        }
    }
    return &e;
}

[[gnu::always_inline]] unsigned BlockCache::execute(LongCpu& c,unsigned budget,Chain* chain,u64 token){
    const Entry* found=nullptr;
    const unsigned offset=c.ip&4095;
    // Fold the complete page offset onto one 64-bit validity mask.
    const unsigned pos=(offset^(offset>>6))&63;
    auto* hot=chain?chain->hot:nullptr;
    Link* link=nullptr;
    bool bind=false;
    if(hot){
        auto& ctx=hot->current();
        // This page already passed selectCodePage(). A CR3 change kills
        // branches, but the identical protected physical source may still
        // supply a descriptor after a fresh execute-permission check.
        auto& slot=hot->map[(c.ip^(c.ip>>14)^(c.ip>>28))&(TurnCache::capacity-1)];
        link=&slot;
#ifdef LAYER_PROFILE
        ++stats.turnProbes;
#endif
        bool reuse=slot.ip==c.ip && slot.physical==chain->physical &&
                   slot.generation==chain->generation;
        if(reuse && slot.domain!=ctx.outcome.domain){
            const auto& e=slot.entry;
            reuse=e.heat==Entry::direct || arena.ready(e.code);
            // The host or a parked device could have changed any byte
            // between windows. Recheck this exact descriptor in place,
            // even if its original content-hash slot was evicted.
            if(reuse && slot.window!=hot->window){
                LAYER_SCOPE(c.meter,Verify);
                const auto* src=c.code+offset;
                LAYER_COUNT(c.meter,verified+=(e.length>8));
                reuse=le64(src)==e.key &&
                      (e.length<=8 || privateSuffix(src,arena.entry(e.code)-e.length,e.length));
                if(!reuse)LAYER_COUNT(c.meter,changed++);
                else slot.window=hot->window;
            }
        }
        if(reuse){
            found=&slot.entry;
            if(found->count>budget || ((found->condition&Entry::vectorBit) && (c.cr0&8)))return 0;
            bind=slot.domain!=ctx.outcome.domain;
            ++stats.linked;
#ifdef LAYER_PROFILE
            ++stats.turnHits;
#endif
        }else{
            found=lookup(c,budget,chain);
            if(!found)return 0;
            slot.entry=*found;
            slot.window=hot->window;
            slot.physical=chain->physical;
            slot.generation=chain->generation;
            bind=true;
        }
        if(bind){
            // The descriptor table is shared by all four contexts. Retire
            // live incoming links in the previous owner before rebinding.
            if(slot.domain && slot.domain!=ctx.outcome.domain){
                auto& old=hot->contexts[(slot.domain-1)&3].outcome;
                if(old.domain==slot.domain)old.domain+=hot->contexts.size();
            }
            slot.domain=ctx.outcome.domain;
        }
    }else if(chain && (chain->valid&(1ULL<<pos)) && chain->links[pos].ip==c.ip){
        link=&chain->links[pos];
        found=&link->entry;
        if(found->count>budget)return 0;
        ++stats.linked;
    }else{
        found=lookup(c,budget,chain);
        if(!found)return 0;
        if(chain){
            link=&chain->links[pos];
            link->entry=*found;
            chain->valid|=1ULL<<pos;
            bind=true;
        }
    }
    Link* edge=nullptr;
    if(chain){
        if(bind){
            link->ip=c.ip;
            link->next=nullptr;
            link->alternate=nullptr;
            if(found->condition&Entry::edgeBit){
                link->target=arena.entry(found->code)+Translator::Buffer::edgeOffset;
                link->charge=u64(found->count)-(1ULL<<32);
                link->outcome=hot?&hot->current().outcome:&chain->outcome;
                link->gate=c.gate;
                if(hot){
                    auto& ctx=hot->current();
                    ctx.targets[NativeEdge::bucket(c.ip)]={link,ctx.outcome.domain};
                }
            }else link->target=nullptr;
        }
        if(found->condition&Entry::edgeBit){
            edge=link;
            if(auto* prior=chain->prior;prior && prior->next!=edge){
                const unsigned pc=prior->entry.condition&Entry::conditionMask;
                if(pc && pc!=17)
                    prior->alternate=prior->next;
                prior->next=edge;
            }
            edge->outcome->last=nullptr;
        }
        chain->prior=nullptr;
    }
    if(found->heat==Entry::direct){
        LAYER_COUNT(c.meter,direct++);
        const unsigned condition=found->condition&Entry::conditionMask;
        if(condition==18)c.ip=c.q[found->jump];
        else {
            c.ip+=found->length;
            if(condition==17 || c.test(condition-1))c.ip+=i64(found->jump);
        }
        c.entering=true;
        return 1;
    }
    const auto* address=arena.entry(found->code);
    const u64 start=c.ip;
    unsigned total=0;
    do{
        u64 result;
        LAYER_COUNT(c.meter,calls++);
        {
            LAYER_SCOPE(c.meter,Native);
            result=enter(address,&c,c.fast.data(),token,budget-total-found->count,edge);
        }
        if(edge && edge->outcome->last){
            const auto balance=edge->outcome->balance;
            const unsigned hops=unsigned(balance>>32);
            edge=static_cast<Link*>(edge->outcome->last);
            found=&edge->entry;
#ifdef LAYER_PROFILE
            if(hops && ((edge->ip^start)>>12))++stats.crossRuns;
#endif
            total=budget-u32(balance)-found->count;
            stats.entries+=hops;
            stats.instructions+=total;
            stats.linked+=hops;
            stats.nativeLinks+=hops;
        }
        const auto& e=*found;
        const unsigned condition=e.condition&Entry::conditionMask;
        const unsigned done=result&127;
        const bool branch=result&Translator::taken;
        const unsigned repeats=unsigned(result>>32);
        const unsigned retired=done+repeats*e.count;
        stats.entries+=1+repeats;
        stats.instructions+=retired;
        if(!branch && done!=e.count){
            ++stats.misses;
            LAYER_COUNT(c.meter,prefix+=done);
            LAYER_COUNT(c.meter,guards[(result>>28)&7]++);
        }
        total+=retired;
        // A guard can stop at instruction zero of the next iteration.
        // Registers and flags from completed iterations are still visible.
        // A linked target can fail its first guard. W13 still holds the
        // flags of the last completed predecessor in that case.
        if(total)c.flags=(c.flags&~u64(mathFlags))|((result>>16)&mathFlags);
        if(!done){
            c.entering=false;
            break;
        }
        if(branch || done!=e.count || condition!=18){
            c.ip+=u8(result>>8);
            if(!branch && done==e.count && condition){
#if defined(__aarch64__)
                if(condition==17 || (result&Translator::a64Jump))c.ip+=i64(e.jump);
#else
                if(condition==17 || c.test(condition-1))c.ip+=i64(e.jump);
#endif
            }
        }
        c.entering=branch || done==e.count;
        if(edge){
            if(!branch && done==e.count)chain->prior=edge;
            break;
        }
        if(c.ip!=start || !c.entering || budget-total<e.count)break;
        // A shared self-edge can avoid the hash dispatch, never coherence:
        // poll the bus and re-read the entire instruction span before
        // *each* re-entry. On a change, leave the new lookup to accelerate.
        if(c.gate){
            if(c.gate->load(std::memory_order_relaxed)>=busRequest)break;
            const auto* src=c.code+(start&4095);
            if(LongCpu::sharedRead(src,8)!=e.key ||
               (e.length>8 && !orderedSuffix(src,address-e.length,e.length)))break;
        }
    }while(true);
    return total;
}

unsigned BlockCache::execute(LongCpu& c,unsigned budget){
    return execute(c,budget,nullptr,c.stamp|unsigned(bool(c.cs&3)));
}

void LongCpu::enableTranslation(){
    if(!bus.translateBlocks || blocks || unavailable)return;
    // Reserve a larger working set only on the two-core graphical guest.
    // The code mapping is still published one page at a time. Neither
    // these tables nor their capacities are part of a saved machine.
    bool desktop=false;
#if defined(__aarch64__)
    desktop=bus.cooperative && bus.graphics3D && group && group->count==2;
#endif
    blocks.reset(new(std::nothrow)BlockCache(desktop));
    if(desktop && (!blocks || !blocks->blocks))blocks.reset(new(std::nothrow)BlockCache);
    if(!blocks || !blocks->blocks){
        blocks.reset();unavailable=true;
    }else if(desktop){
        if(auto* expanded=new(std::nothrow)Cached[65536]){
            cache.reset(expanded);slots=65536;
        }
    }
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
    const auto& t = execSlot(tag);
    if (t.tag != tag || t.epoch != epoch || t.base > bus.ram.size() - 4096)
        return false;
    codeTag = next;
    code = bus.ram.data() + t.base;
    return true;
}

unsigned LongCpu::accelerate(unsigned budget){
    LAYER_SCOPE(meter,DispatchLoop);
    if(!entering || budget<2 || unavailable || compat32 || !(cr0&0x80000000) ||
        (flags&TF) || repeats)return 0;
    if(!selectCodePage()){LAYER_COUNT(meter,fetchMiss++);return 0;}
    unsigned total=0;
    // Local chains cannot revisit another page, which could have been
    // written through an alias. In rotating mode protected physical pages
    // have no writable fast entry anywhere; link only those to one another.
    BlockCache::Chain chain;
    const u64 token=stamp|unsigned(bool(cs&3));
    auto* const cache=blocks.get();
    auto* const activeGate=gate;
    const bool rotating=bus.turnCacheActive && !activeGate && group;
    if(rotating){
        if(!cache->turns)cache->turns.reset(new(std::nothrow)BlockCache::TurnCache);
        if(cache->turns)cache->turns->select(bus.codeWindow,(cs&3)|(cr0&8));
    }
    u32 physical=0;
    auto pageLinks=[&]() -> BlockCache::Chain* {
        if(!activeGate && !rotating)return &chain;
        if(!group)return nullptr;
        physical=u32((code-bus.ram.data())>>12);
        const u32 generation=group->codePages[physical];
        if(rotating){
            chain.physical=physical;chain.generation=generation;
            chain.hot=(generation&1)?cache->turns.get():nullptr;
            return &chain;
        }
        return generation&1 ? &chain : nullptr;
    };
    auto* links=pageLinks();
    u64 page=ip>>12;
    for(;;){
        unsigned n=cache->execute(*this,budget,links,token);
        if(!n){entering=false;break;}
        if((!links || (rotating && !chain.hot)) && group && pendingCount<pendingCode.size() &&
           (!pendingCount || pendingCode[pendingCount-1]!=physical))
            pendingCode[pendingCount++]=physical;
        total+=n;
        budget-=n;
        if(budget<Translator::limit || !entering || unavailable ||
           (activeGate && activeGate->load(std::memory_order_relaxed)>=busRequest))break;
        // The CPL, generation and mode are fixed for this uninterrupted
        // run. Only a page transition requires another execute TLB probe.
        if((ip>>12)!=page){
            LAYER_COUNT(meter,pages++);
            bool wasHot=chain.hot!=nullptr;
            if(!selectCodePage()){LAYER_COUNT(meter,fetchMiss++);break;}
            links=pageLinks();
            if(!wasHot || !chain.hot)chain.clear();
            page=ip>>12;
        }
    }
    return total;
}

TranslationStats Machine::translationStats() const{
    TranslationStats t{};
    if(longCpu)t=longCpu->translationStats();
    if(cluster)for(unsigned i=1;i<cluster->count;++i){
        if(!cluster->cores[i])continue;
        auto s=cluster->cores[i]->translationStats();
        t.instructions+=s.instructions;t.entries+=s.entries;
        t.linked+=s.linked;t.nativeLinks+=s.nativeLinks;
#ifdef LAYER_PROFILE
        t.turnProbes+=s.turnProbes;t.turnHits+=s.turnHits;t.crossRuns+=s.crossRuns;
#endif
        t.compiled+=s.compiled;t.misses+=s.misses;t.unavailable|=s.unavailable;
    }
    return t;
}
} // namespace layer

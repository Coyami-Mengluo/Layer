#include "translate.h"
#include <cstddef>
#if defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#include <asm/hwcap.h>
#endif

namespace layer {
namespace {
bool haveLse(){
#if defined(__aarch64__) && defined(__linux__) && defined(HWCAP_ATOMICS) && !defined(LAYER_NO_LSE)
    static const bool present=(getauxval(AT_HWCAP)&HWCAP_ATOMICS)!=0;
    return present;
#else
    return false;
#endif
}
// AAPCS64 leaf: x0 = registers, x1 = data page slots, x2 = current tag.
// Only caller-saved integer registers are used, leaving platform x18 alone.
struct A64 {
    using Op=Translator::Op;
    using Node=Translator::Node;
    static constexpr unsigned file=0,table=1,token=2,a=3,b=4,result=5,ptr=6,
        tmp=7,u=8,v=9,status=13,zr=31;
    Translator::Buffer& out;
    struct Exit {unsigned at,count,offset,condition,reason;};
    std::array<Exit,4*Translator::limit> exits{};
    unsigned nExit=0;
    // The guard and branch stubs execute at most once per block. Save
    // emitter metadata, not guest data, to materialize only the registers
    // visible at that exact exit. Cold paths may share one stub per node.
    struct SpillState {unsigned gprs,vectors;std::array<u8,16> homes;};
    std::array<SpillState,Translator::limit> before{};
    struct PackedRead {unsigned at,d,n;};
    std::array<PackedRead,2*Translator::limit> reads{};
    unsigned nRead=0;
    bool shared=false,packedRead=false,lse=false;
    // Exclusive backedges and inter-block links use these registers in
    // mutually exclusive ways. X18 remains reserved for Android.
    static constexpr unsigned credit=16, repeats=17;
    static constexpr unsigned edge=16,balance=17;
    bool repeat=false;
    enum class Nzcv {None, Add, Sub, IncDec};
    Nzcv previous=Nzcv::None;

    void emit(u32 ins){out.word(ins);}
    void literal(unsigned reg,u64 value){
        if(value<=65535){emit(0xd2800000|(u32(value)<<5)|reg);return;}
        // MOVN fills all the other halfwords with ones. Start with it for
        // sign-extended constants rather than patching every high halfword.
        unsigned words=value<=UINT32_MAX?2:4;
        unsigned wide=words==4?0x80000000u:0;
        int advantage=0;
        for(unsigned i=0;i<words;++i){
            auto w=u16(value>>(16*i));
            advantage+=(w==65535)-(w==0);
        }
        bool negative=advantage>0,first=true;
        for(unsigned i=0;i<words;++i){
            u32 w=u16(value>>(16*i));
            if(w==(negative?65535u:0u) && (!first || i+1<words))continue;
            u32 opcode=first?(negative?0x12800000:0x52800000):0x72800000;
            if(first && negative)w^=65535;
            emit(wide|opcode|(i<<21)|(w<<5)|reg);
            first=false;
        }
    }
    // A logical immediate is a repeated power-of-two element containing
    // one rotated run of ones. Return only the encoding, never guest bits.
    static u32 bitMask(u64 value,unsigned bits){
        constexpr u32 invalid=~0u;
        u64 mask=UINT64_MAX>>(64-bits);
        value&=mask;
        if(!value || value==mask)return invalid;
        while(bits>2 && (value>>(bits/2))==(value&(mask>>(bits/2)))){
            bits/=2;
            mask>>=bits;
            value&=mask;
        }
        bool wraps=(value&1) && (value>>(bits-1));
        if(wraps)value^=mask;
        unsigned start=std::countr_zero(value);
        value>>=start;
        if(value&(value+1))return invalid;
        unsigned ones=std::countr_one(value);
        if(wraps){start+=ones;ones=bits-ones;}
        return ((bits==64?1u:0u)<<22)|(((-start)&(bits-1))<<16)|
               ((((-2u*bits)&63)|(ones-1))<<10);
    }
    static unsigned size(unsigned bytes){return std::countr_zero(bytes)<<30;}
    // Volatile integer registers that do not overlap the ABI arguments,
    // temporary registers or the platform register. A destination gets a
    // fresh register: flags can still inspect both pre-operation operands.
    static constexpr unsigned pool=(7u<<10)|(15u<<14);
    unsigned freeRegs=pool,pending=0;
    std::array<u8,16> host{};
    unsigned reserve(unsigned fallback){
        if(!freeRegs)return fallback;
        unsigned r=std::countr_zero(freeRegs);
        freeRegs&=freeRegs-1;
        return r;
    }
    void flush(unsigned reg){
        if(pending&(1u<<reg)){
            emit(0xf9000000|(reg<<10)|(file<<5)|host[reg]);
            pending&=~(1u<<reg);
        }
    }
    void forget(unsigned reg){
        if(host[reg])freeRegs|=1u<<host[reg];
        host[reg]=0;
        pending&=~(1u<<reg);
    }
    void load(unsigned d,unsigned base,unsigned offset,unsigned n=8){
        static_assert(offsetof(Registers,q)==0 && sizeof(Registers::q)==128);
        if(base==file && offset<128 && host[offset/8]){
            auto r=host[offset/8];
            if(n<4)extract(d,r,8*(offset%8),8*n);
            else binary(n==8?0xaa000000:0x2a000000,d,zr,r);
            return;
        }
        emit(0x39400000|size(n)|((offset/n)<<10)|(base<<5)|d);
    }
    unsigned gpr(unsigned reg,unsigned fallback){
        if(host[reg])return host[reg];
        auto d=reserve(fallback);
        load(d,file,reg*8);
        if(d!=fallback)host[reg]=u8(d);
        return d;
    }
    void save(unsigned d,unsigned offset,unsigned n){
        if(offset<128){
            unsigned reg=offset/8;
            // A byte or word merge must retain the older high bits.
            if(n<4)flush(reg);
            forget(reg);
            if(pool&(1u<<d)){
                host[reg]=u8(d);
                pending|=1u<<reg;
                return;
            }
        }
        if(n==4)n=8;
        emit(0x39000000|size(n)|((offset/n)<<10)|(file<<5)|d);
    }
    void readMem(unsigned d,unsigned n){
        // Keep aligned LDAR on the hot path. Never issue a misaligned
        // ordered access, even on CPUs which support ordinary unaligned LDR.
        if(packedRead && n>1){
            if(nRead>=reads.size()){out.good=false;return;}
            emit(0xf240001f|((std::countr_zero(n)-1)<<10)|(ptr<<5)); // TST
            reads[nRead++]={out.used,d,n};
            emit(0); // B.NE to cold fixup
        }
        emit((shared?0x08dffc00u:0x39400000u)|size(n)|(ptr<<5)|d);
    }
    // Match LongCpu::sharedRead using one or two aligned acquire loads.
    // The whole operand was page-checked before the branch. Do not touch a
    // second word if the first suffices (it could be on the next page).
    // Only the destination and address-check scratch registers are changed.
    void fixup(PackedRead e){
        out.patch(e.at,0x54000001|(((out.used-e.at)/4)<<5));
        emit(0x92000000|bitMask(~7ULL,64)|(ptr<<5)|tmp); // AND X7,X6,#-8
        lsl(u,ptr,3); // LSRV/LSLV mask the shift to six bits
        emit(0xc8dffc00|(tmp<<5)|e.d);
        binary(0x9ac02400,e.d,e.d,u); // LSRV
        unsigned skip=0;
        if(e.n<8){
            extract(v,ptr,0,3);
            emit(0xf100001f|((8-e.n)<<10)|(v<<5));
            skip=out.used;emit(0);
        }
        emit(0x91000000|(8<<10)|(tmp<<5)|tmp);
        emit(0xc8dffc00|(tmp<<5)|v);
        binary(0xcb000000,u,zr,u);
        binary(0x9ac02000,v,v,u); // LSLV
        binary(0xaa000000,e.d,e.d,v);
        if(skip){
            out.patch(skip,0x54000009|(((out.used-skip)/4)<<5)); // B.LS
            extract(e.d,e.d,0,e.n*8);
        }
        emit(0x14000000|(((e.at+8-out.used)>>2)&0x03ffffff)); // resume after LDAR
    }
    void writeMem(unsigned d,unsigned n){emit((shared?0x089ffc00u:0x39000000u)|size(n)|(ptr<<5)|d);}
    void binary(u32 op,unsigned d,unsigned l,unsigned r,unsigned shift=0){
        emit(op|(r<<16)|(shift<<10)|(l<<5)|d);
    }
    void extract(unsigned d,unsigned r,unsigned lsb,unsigned length,bool sign=false,bool wide=true){
        emit(((wide?0xd3400000u:0x53000000u)^(sign?0x40000000u:0u))|
            (lsb<<16)|((lsb+length-1)<<10)|(r<<5)|d);
    }
    void lsl(unsigned d,unsigned r,unsigned shift,bool wide=true){
        unsigned width=wide?64:32;
        emit((wide?0xd3400000u:0x53000000u)|(((width-shift)&(width-1))<<16)|
            ((width-1-shift)<<10)|(r<<5)|d);
    }
    void cset(unsigned d,unsigned condition){
        emit(0x1a9f07e0|((condition^1)<<12)|d);
    }
    void bail(unsigned condition,unsigned count,unsigned offset,unsigned reason=0){
        if(nExit>=exits.size()){out.good=false;return;}
        exits[nExit++]={out.used,count,offset,condition,reason};
        emit(0);
    }
    void finish(unsigned count,unsigned offset){
        if(out.edge){
            // Report the final block even on its first faulting instruction.
            static_assert(offsetof(NativeEdge::Exit,balance)==8);
            emit(0xb4000000|(3u<<5)|edge); // CBZ X16,normal
            load(v,edge,offsetof(NativeEdge,outcome));
            emit(0xa9000000|(balance<<10)|(v<<5)|edge); // STP X16,X17,[X9]
        }
        literal(tmp,(offset<<8)|count);
        binary(0x2a000000,0,tmp,status,16);
        if(repeat)binary(0xaa000000,0,0,repeats,32); // ORR X0,X0,X17,LSL #32
        emit(0xd65f03c0); // RET
    }
    // The edge record is private to this CPU and can only name an entry
    // validated in this execute domain. A direct-mapped slot
    // may have been repurposed: check both full IP and eligibility again.
    void tail(const Translator::Plan& p){
        static_assert(offsetof(NativeEdge,ip)==0 && offsetof(NativeEdge,target)==8);
        std::array<unsigned,5> miss{};
        miss[0]=out.used;emit(0); // no link table for standalone calls
        const bool multiTarget=!shared && (p.condition==18 || (p.condition>=1 && p.condition<=16));
        const bool probeTable=!shared;
        load(a,file,offsetof(Registers,ip));
        auto advance=[&](i64 delta){
            if(delta>=-4095 && delta<=4095){
                emit((delta<0?0xd1000000:0x91000000)|(unsigned(delta<0?-delta:delta)<<10)|(a<<5)|a);
            }else{
                literal(b,u64(delta));
                binary(0x8b000000,a,a,b);
            }
        };
        if(p.condition==17)advance(i64(p.length)+p.jump);
        else if(p.condition!=18){
            advance(p.length);
            if(p.condition){
                unsigned at=out.used;emit(0);
                advance(p.jump);
                out.patch(at,0x36000000|(15u<<19)|(((out.used-at)/4)<<5)|status); // TBZ
            }
        }
        load(ptr,edge,offsetof(NativeEdge,next));
        miss[1]=out.used;emit(0);
        unsigned stop=0;
        if(shared){
            // A writer must never wait for a full translated loop. Return
            // the completed predecessor, without charging its successor.
            static_assert(busRequest<4096 && std::atomic<u32>::is_always_lock_free);
            load(v,edge,offsetof(NativeEdge,gate));
            emit(0x88dffc00|(v<<5)|v); // LDAR W9,[X9]
            emit(0x7100001f|(busRequest<<10)|(v<<5)); // CMP W9,#busRequest
            stop=out.used;emit(0);
        }
        emit(0xa9400000|(u<<10)|(ptr<<5)|tmp); // LDP X7,X8,[X6]
        binary(0xeb000000,zr,a,tmp);
        unsigned stale=0;
        if(probeTable){
            // Try the primary target, optional secondary target (taken/not-taken
            // for Jcc or two targets for RET/indirect), then the per-vCPU table.
            static_assert(offsetof(NativeEdge::Exit,index)==16 &&
                          offsetof(NativeEdge::Exit,domain)==24 &&
                          sizeof(NativeEdge::Destination)==16 && NativeEdge::targets==8192);
            unsigned primary=out.used;emit(0); // B.EQ candidate
            auto patchHere=[&](unsigned pos,u32 op){out.patch(pos,op|(((out.used-pos)/4)<<5));};
            patchHere(miss[1],0xb4000000|ptr); // no primary
            unsigned secondary=0;
            if(multiTarget){
                load(ptr,edge,offsetof(NativeEdge,alternate));
                unsigned empty=out.used;emit(0);
                emit(0xa9400000|(u<<10)|(ptr<<5)|tmp);
                binary(0xeb000000,zr,a,tmp);
                secondary=out.used;emit(0);
                patchHere(empty,0xb4000000|ptr);
            }
            load(v,edge,offsetof(NativeEdge,outcome));
            emit(0xa9410000|(tmp<<10)|(v<<5)|ptr); // LDP X6,X7,[X9,#16]
            miss[1]=out.used;emit(0); // no protected table
            binary(0xca400000,u,a,a,13); // EOR X8,X3,X3,LSR #13
            emit(0x92403000|(u<<5)|u); // AND X8,X8,#8191
            binary(0x8b000000,ptr,ptr,u,4);
            emit(0xa9400000|(u<<10)|(ptr<<5)|ptr); // descriptor, domain
            binary(0xeb000000,zr,tmp,u);
            stale=out.used;emit(0);
            // Domain zero is never published. A matching slot is a
            // host pointer, but its descriptor may now name another IP.
            emit(0xa9400000|(u<<10)|(ptr<<5)|tmp);
            binary(0xeb000000,zr,a,tmp);
            patchHere(primary,0x54000000);
            if(secondary)patchHere(secondary,0x54000000);
        }
        miss[2]=out.used;emit(0);
        miss[3]=out.used;emit(0);
        load(v,ptr,offsetof(NativeEdge,charge));
        binary(0x6b000000,zr,balance,v); // CMP W17,W9
        miss[4]=out.used;emit(0);
        // Subtract the next count and increment the high-word hop count
        // together. No borrow is possible after the unsigned credit test.
        binary(0xcb000000,balance,balance,v);
        binary(0xaa000000,edge,zr,ptr);
        emit(0xf9000000|((offsetof(Registers,ip)/8)<<10)|(file<<5)|a);
        emit(0xd61f0000|(u<<5)); // BR X8, with W13 still holding live flags
        const u32 ops[]={0xb4000000|edge,0xb4000000|ptr,0x54000001,0xb4000000|u,0x54000003};
        for(unsigned i=0;i<miss.size();++i)
            out.patch(miss[i],ops[i]|(((out.used-miss[i])/4)<<5));
        if(shared)out.patch(stop,0x54000002|(((out.used-stop)/4)<<5)); // B.HS
        if(stale)out.patch(stale,0x54000001|(((out.used-stale)/4)<<5)); // B.NE
    }
    void address(const Node& node,unsigned i) {
        auto& t=node.insn;
        if(node.continuation){
            // The preceding pair of ordered 64-bit vector accesses left
            // the pointer on its second half, eight bytes past the start.
            int shift=node.delta-(shared && t.width==16?8:0);
            if(shift)emit((shift<0?0xd1000000u:0x91000000u)|
                          (unsigned(shift<0?-shift:shift)<<10)|(ptr<<5)|ptr);
            return;
        }
        if(node.part){
            emit((node.write?0xd1000000u:0x91000000u)|(8<<10)|(ptr<<5)|ptr);
            return;
        }
        unsigned base=ptr;
        if(node.stack)base=gpr(SP,ptr);
        else if(t.b<16)base=gpr(t.b,ptr);
        else if(t.b==17)load(ptr,file,offsetof(Registers,ip));
        else base=zr;
        if(!node.stack && t.index<16){
            auto index=gpr(t.index,tmp);
            binary(0x8b000000,ptr,base,index,t.scale);
            base=ptr;
        }
        i64 disp=node.stack?(node.write?-8:0):i64(t.disp)+(t.b==17?i64(node.at+t.length):0);
        if(base==zr){
            literal(ptr,u64(disp));
            base=ptr;disp=0;
        }
        unsigned logical=ptr;
        if(disp){
            u32 absolute=u32(disp<0?-disp:disp);
            if(absolute<4096)
                emit((disp<0?0xd1000000u:0x91000000u)|(absolute<<10)|(base<<5)|ptr);
            else {
                literal(tmp,absolute);
                binary(disp<0?0xcb000000:0x8b000000,ptr,base,tmp);
            }
        }else if(node.memory)logical=base;
        else if(base!=ptr)binary(0xaa000000,ptr,zr,base);
        if(!node.memory)return;
        if(!node.stack && t.segment){
            load(tmp,file,t.segment==0x64?offsetof(Registers,fs):offsetof(Registers,gs));
            binary(0x8b000000,ptr,logical,tmp);
            logical=ptr;
        }
        unsigned alignment=packedRead?1:node.alignment(shared);
        if(alignment>1){
            unsigned bits=std::countr_zero(alignment);
            emit(0xf240001f|((bits-1)<<10)|(logical<<5)); // TST address, #(width-1)
            bail(1,i,node.at,2);
        }
        extract(tmp,logical,12,std::countr_zero(fastPages));
        binary(0x8b000000,tmp,table,tmp,4);
        if(node.write)emit(0x91400000|((fastPages*sizeof(FastPage)/4096)<<10)|(tmp<<5)|tmp);
        // Read this CPU's tag and host base together. The base may only
        // be used after comparing the full page, privilege and generation.
        static_assert(offsetof(FastPage,host)==8);
        emit(0xa9400000|(v<<10)|(tmp<<5)|tmp); // LDP X7,X9,[X7]
        extract(u,logical,12,52);
        binary(0xaa000000,u,token,u,12);
        binary(0xeb000000,zr,tmp,u);
        bail(1,i,node.at,1);
        if(node.write){
            load(u,file,offsetof(Registers,code));
            binary(0xeb000000,zr,v,u);
            bail(0,i,node.at,3);
        }
        extract(ptr,logical,0,12);
        if(node.extent || t.width>alignment){
            auto off=ptr;
            if(node.before){
                emit(0xd1000000|(unsigned(node.before)<<10)|(ptr<<5)|tmp);
                off=tmp;
            }
            unsigned bytes=node.extent?node.extent:t.width;
            emit(0xf100001f|((4096-bytes)<<10)|(off<<5));
            bail(8,i,node.at,4);
        }
        if(node.span>1){
            unsigned bound=node.write?8*(node.span-1):4096-8*node.span;
            emit(0xf100001f|(bound<<10)|(ptr<<5));
            bail(node.write?3:8,i,node.at,4);
        }
        binary(0x8b000000,ptr,v,ptr);
    }

    // ADDS/SUBS already provide N, Z, C and V. The small integer paths
    // left-align the operands before arithmetic, so their NZCV is valid too.
    void flags(const Node& node,bool arithmetic,bool subtract,
               unsigned left=a,unsigned right=b,unsigned dest=result,int immediate=-1){
        unsigned live=node.flags;
        // All instructions below the arithmetic path preserve host NZCV.
        if(arithmetic)previous=node.preserveCarry?Nzcv::IncDec:subtract?Nzcv::Sub:Nzcv::Add;
        if(node.preserveCarry)extract(status,status,0,1);
        else if(arithmetic && (live&CF))cset(status,subtract?3:2);
        else literal(status,0);
        if(arithmetic && (live&OF)){
            cset(u,6);
            binary(0x2a000000,status,status,u,11);
        }
        if(arithmetic && (live&AF)){
            binary(0x4a000000,u,left,dest);
            if(immediate<0)binary(0x4a000000,u,u,right);
            extract(u,u,4,1);
            if(immediate>=0 && (immediate&16))emit(0x52000000|(u<<5)|u);
            binary(0x2a000000,status,status,u,4);
        }
        if(live&ZF){
            if(!arithmetic)binary(0xeb000000,zr,dest,zr);
            cset(u,0);
            binary(0x2a000000,status,status,u,6);
        }
        if(live&SF){
            if(arithmetic)cset(u,4);
            else extract(u,dest,node.insn.width*8-1,1);
            binary(0x2a000000,status,status,u,7);
        }
        if(live&PF){
            binary(0x4a400000,u,dest,dest,4);
            binary(0x4a400000,u,u,u,2);
            binary(0x4a400000,u,u,u,1);
            emit(0x52000000|(u<<5)|u); // EOR W8,W8,#1
            emit(0x331e0000|(u<<5)|status); // BFI W13,W8,#2,#1
        }
    }
    // V16..V31 are volatile under AAPCS64. Assign each guest XMM a home
    // for the duration of one leaf block. Only load a value on first use
    // and only spill modified registers at observable exits.
    unsigned present=0,dirty=0;
    static unsigned xmm(unsigned r){return 16+r;}
    unsigned source(unsigned r){
        if(!(present&(1u<<r))){
            static_assert(offsetof(Registers,xmm)%16==0);
            auto off=offsetof(Registers,xmm)/16+r;
            emit(0x3dc00000|(off<<10)|(file<<5)|xmm(r));
            present|=1u<<r;
        }
        return xmm(r);
    }
    void modified(unsigned r){
        present|=1u<<r;
        dirty|=1u<<r;
    }
    void spill(){
        // Only pair stores within the private register file. Guest RAM
        // retains its own ordering and alignment rules.
        while(pending){
            unsigned r=std::countr_zero(pending);
            if(pending&(2u<<r)){
                emit(0xa9000000|(r<<15)|(host[r+1]<<10)|(file<<5)|host[r]);
                pending&=~(3u<<r);
            }else flush(r);
        }
        while(dirty){
            unsigned r=std::countr_zero(dirty);
            auto off=offsetof(Registers,xmm)/16+r;
            static_assert(offsetof(Registers,xmm)/16+15<64);
            if(dirty&(2u<<r)){
                emit(0xad000000|(off<<15)|(xmm(r+1)<<10)|(file<<5)|xmm(r));
                dirty&=~(3u<<r);
            }else{
                emit(0x3d800000|(off<<10)|(file<<5)|xmm(r));
                dirty&=dirty-1;
            }
        }
    }
    void qcopy(unsigned d,unsigned s){
        if(d!=s)binary(0x4ea01c00,d,s,s); // ORR
    }
    void qread(unsigned d){
        if(!shared){emit(0x3dc00000|(ptr<<5)|d);return;}
        // Match the interpreter's two ordered 64-bit transfers for SMP.
        readMem(a,8);
        emit(0x91000000|(8<<10)|(ptr<<5)|ptr);
        readMem(b,8);
        emit(0x9e670000|(a<<5)|d);
        emit(0x4e181c00|(b<<5)|d);
    }
    void qwrite(unsigned s){
        if(!shared){emit(0x3d800000|(ptr<<5)|s);return;}
        emit(0x4e083c00|(s<<5)|a);
        emit(0x4e183c00|(s<<5)|b);
        writeMem(a,8);
        emit(0x91000000|(8<<10)|(ptr<<5)|ptr);
        writeMem(b,8);
    }

    // SHUFPS selects its low half from the left input. PSHUFD selects
    // every lane from the right. Specialize broadcasts and permutations,
    // including SHUFPS with aliased inputs.
    void shuffle(unsigned d,unsigned l,unsigned r,unsigned selector){
        if(l==r){
            if(selector==(selector&3)*0x55){
                emit(0x4e040400|((selector&3)<<19)|(r<<5)|d); // DUP
                return;
            }
            switch(selector){
                case 0xe4:qcopy(d,r);return;
                case 0xb1:emit(0x4ea00800|(r<<5)|d);return; // REV64
                case 0x4e:binary(0x6e004000,d,r,r);return; // EXT #8
                case 0xa0:binary(0x4e802800,d,r,r);return; // TRN1
                case 0xf5:binary(0x4e806800,d,r,r);return; // TRN2
            }
        }
        unsigned out=(d==l || d==r)?2:d;
        for(unsigned i=0;i<4;++i){
            unsigned lane=(selector>>(2*i))&3;
            emit(0x6e040400|(i<<19)|(lane<<13)|((i<2?l:r)<<5)|out); // INS
        }
        qcopy(d,out);
    }
    void packed(const Op& t,unsigned d,unsigned r){
        unsigned lanes=(t.fn&3u)<<22;
        unsigned fp=t.value==1?1u<<22:0;
        auto pair=[&](u32 op){binary(op,d,d,r);};
        switch(t.fn){
            case 0x58:pair(0x4e20d400|fp);break; // FADD
            case 0x59:pair(0x6e20dc00|fp);break; // FMUL
            case 0x5b:emit(0x4e21d800|(r<<5)|d);break; // SCVTF
            case 0x5c:pair(0x4ea0d400|fp);break; // FSUB
            case 0x5e:pair(0x6e20fc00|fp);break; // FDIV
            case 0x60:case 0x61:case 0x62:pair(0x4e003800|lanes);break; // ZIP1
            case 0x68:case 0x69:case 0x6a:pair(0x4e007800|lanes);break; // ZIP2
            case 0x6c:pair(0x4ec03800);break;
            case 0x6d:pair(0x4ec07800);break;
            case 0x64:case 0x65:case 0x66:pair(0x4e203400|lanes);break; // CMGT
            case 0x74:case 0x75:case 0x76:pair(0x6e208c00|lanes);break; // CMEQ
            case 0x70:case 0xc6:shuffle(d,t.fn==0x70?r:d,r,t.value);break;
            case 0xd4:pair(0x4ee08400);break; // ADD .2D
            case 0xd5:pair(0x4e609c00);break; // MUL .8H
            case 0xda:pair(0x6e206c00);break; // UMIN
            case 0xde:pair(0x6e206400);break; // UMAX
            case 0xea:pair(0x4e606c00);break; // SMIN
            case 0xee:pair(0x4e606400);break; // SMAX
            case 0xdb:pair(0x4e201c00);break; // AND
            case 0xdf:binary(0x4e601c00,d,r,d);break; // BIC
            case 0xeb:pair(0x4ea01c00);break; // ORR
            case 0xef:pair(0x6e201c00);break; // EOR
            case 0xf8:case 0xf9:case 0xfa:case 0xfb:pair(0x6e208400|lanes);break;
            case 0xfc:case 0xfd:case 0xfe:pair(0x4e208400|lanes);break;
            default:out.good=false;
        }
    }
    void vector(const Node& node) {
        const auto& t=node.insn;
        unsigned d=xmm(t.a),n=t.width;
        auto fromInt=[&](unsigned dest){
            emit((n==4?0x1e270000u:0x9e670000u)|(a<<5)|dest);
        };
        auto toInt=[&](unsigned src){
            emit((n==4?0x1e260000u:0x9e660000u)|(src<<5)|a);
        };
        if(t.kind==Op::XmmHalf){
            source(t.a);
            unsigned lane=t.fn&4?1u<<20:0;
            if(node.write){
                emit(0x4e083c00|lane|(d<<5)|a);
                writeMem(a,8);
                return;
            }
            if(node.memory){
                readMem(a,8);
                emit(0x4e081c00|lane|(a<<5)|d);
            }else emit(0x6e080400|lane|(t.fn==0x12?1u<<14:0)|(source(t.b)<<5)|d);
        }else if(t.kind==Op::XmmFloat){
            source(t.a);
            unsigned r=1;
            if(node.memory){readMem(a,n);fromInt(r);}
            else r=source(t.b);
            unsigned operation=t.fn==0x59?0:t.fn==0x5e?1:t.fn==0x58?2:3;
            binary(0x1e200800|((n==8?1u:0u)<<22)|(operation<<12),0,d,r);
            // Scalar SSE preserves the rest of the destination.
            emit((n==4?0x6e040400:0x6e080400)|d);
        }else if(t.kind==Op::XmmGprLoad){
            if(node.memory)readMem(a,n);else load(a,file,t.b*8,n);
            fromInt(d);
        }else if(t.kind==Op::XmmGprStore || (t.kind==Op::XmmLowStore && node.write)){
            toInt(source(t.a));
            if(node.write)writeMem(a,n);else save(a,t.b*8,8);
            return;
        }else if(t.kind==Op::XmmLowLoad || t.kind==Op::XmmLowStore){
            if(node.memory){
                readMem(a,n);fromInt(d);
            }else{
                bool store=t.kind==Op::XmmLowStore;
                unsigned dest=store?t.b:t.a,src=source(store?t.a:t.b);
                if(t.fn){
                    unsigned to=source(dest);
                    emit((n==4?0x6e040400:0x6e080400)|(src<<5)|to);
                }else emit(0x1e604000|(src<<5)|xmm(dest)); // FMOV D clears high half
                modified(dest);
                return;
            }
        }else if(t.kind==Op::XmmMask){
            // Compress sign bits into the high byte of each half's product.
            unsigned src=source(t.b);
            literal(tmp,0x8080808080808080ull);
            literal(u,0x0002040810204081ull);
            for(unsigned j:{0u,1u}){
                emit(0x4e083c00|(j<<20)|(src<<5)|a);
                binary(0x8a000000,a,a,tmp);
                binary(0x9b007c00,a,a,u);
                extract(j?b:result,a,56,8);
            }
            binary(0x2a000000,result,result,b,8);
            save(result,t.a*8,8);
            return;
        }else if(t.kind==Op::XmmShift){
            unsigned count=unsigned(t.value),bits=t.big;
            if(!count)return;
            if(count>=bits && t.fn!=4)emit(0x4f00e400|d); // MOVI #0
            else{
                source(t.a);
                if(t.fn==6)emit(0x4f005400|((bits+count)<<16)|(d<<5)|d);
                else emit((t.fn==2?0x6f000400:0x4f000400)|
                    ((2*bits-std::min(count,bits))<<16)|(d<<5)|d);
            }
        }else if(t.kind==Op::XmmLoad){
            if(node.memory)qread(d);else qcopy(d,source(t.b));
        }else if(t.kind==Op::XmmStore){
            unsigned src=source(t.a);
            if(node.memory)qwrite(src);
            else{qcopy(xmm(t.b),src);modified(t.b);}
            return;
        }else if(t.kind==Op::XmmPacked){
            if(t.fn!=0x70 && t.fn!=0x5b)source(t.a);
            unsigned r=1;
            if(node.memory)qread(r);else r=source(t.b);
            packed(t,d,r);
        }else{out.good=false;return;}
        modified(t.a);
    }
    unsigned condition(const Node& node,Nzcv producer){
        // Consume NZCV directly only on the immediately following operation.
        // Address guards overwrite it. ARM subtraction defines C as no borrow.
        if(!node.memory && producer!=Nzcv::None){
            unsigned invert=node.insn.fn&1;
            switch(node.insn.fn>>1){
                case 0:return 6^invert; // overflow
                case 1:
                    if(producer!=Nzcv::IncDec)return (producer==Nzcv::Sub?3:2)^invert;
                    break;
                case 2:return invert; // zero
                case 3:if(producer==Nzcv::Sub)return 9^invert;break;
                case 4:return 4^invert; // negative
                case 6:return 11^invert; // N != V
                case 7:return 13^invert; // Z || N != V
            }
        }
        unsigned source=status;
        if(node.insn.fn>=12){
            extract(tmp,status,11,1);
            binary(0x4a000000,u,status,tmp,7);
            source=u;
        }
        literal(tmp,node.conditionMask());
        binary(0x6a000000,zr,source,tmp);
        return (node.insn.fn&1)?0:1;
    }
    // A lost exclusive reservation exits before the operation. No guest
    // register or flag is modified until STLXR has committed the write.
    // The interpreter can retry and service a waiting device reservation.
    void atomic(const Node& node,unsigned i){
        const auto& t=node.insn;
        bool compare=t.kind==Op::LockedCompare,add=t.kind==Op::LockedAdd;
        unsigned n=t.width,wide=n==8?0x80000000u:0;
        load(b,file,t.a*8,n);
        if(compare)load(u,file,AX*8);
        emit(0xd5033bbf); // DMB ISH
        if(lse){
            // Same alignment, permission, code-page and DMB checks as the
            // exclusive pair. Preserve the full original RAX in X8.
            if(compare){
                binary(0xaa000000,a,zr,u);
                emit(0x08e0fc00|size(n)|(a<<16)|(ptr<<5)|b); // CASAL
            }else{
                emit((add?0x38e00000:0x38e08000)|size(n)|(b<<16)|(ptr<<5)|a); // LDADDAL / SWPAL
            }
        }else{
            emit(0x085ffc00|size(n)|(ptr<<5)|a); // LDAXR
            if(add)binary(wide|0x0b000000,result,a,b);
            if(compare){
                binary(wide|0x6b000000,zr,u,a);
                emit(wide|0x1a800000|(a<<16)|(b<<5)|result); // CSEL result,b,a,EQ
            }
            emit(0x0800fc00|size(n)|(v<<16)|(ptr<<5)|(add||compare?result:b)); // STLXR
            binary(0x6b000000,zr,v,zr);
            bail(1,i,node.at,5);
        }
        emit(0xd5033bbf);
        if(compare){
            binary(0xaa000000,b,zr,a);
            binary(0xaa000000,a,zr,u);
            binary(wide|0x6b000000,result,a,b);
            // Preserve the upper half of RAX only when the comparison succeeds.
            emit(0x9a800000|(b<<16)|(a<<5)|v);
            save(v,AX*8,8);
        }else{
            save(a,t.a*8,8);
            if(node.flags)binary(wide|0x2b000000,result,a,b);
        }
        if(node.flags)flags(node,true,compare);
    }
    void op(const Node& node,unsigned i){
        auto& t=node.insn;
        unsigned n=t.width;
        packedRead=shared && node.memory && !node.write && (n<16 || t.unalignedMove());
        auto producer=previous;
        previous=Nzcv::None;
        // The guards only touch scratch registers, so their failure
        // stubs can perform the stores. Keep dirty values across successful
        // memory accesses and branches that do not leave the trace.
        if((node.memory && !node.continuation) || node.branchMask)
            before[i]={pending,dirty,host};
        if(node.branchMask){
            bail(condition(node,producer),(i+1)|Translator::taken,node.at+t.length+t.value);
            return;
        }
        auto arg=[&](unsigned d,unsigned reg){load(d,file,node.offset(reg),n);};
        auto input=[&](unsigned d,unsigned reg){
            if(n>=4)return gpr(reg,d);
            arg(d,reg);return d;
        };
        auto output=[&](){return n>=4?reserve(result):result;};
        auto saveA=[&](unsigned d){save(d,node.offset(t.a),n);};
        auto lit=[&](unsigned d){literal(d,n==8?u64(i64(t.value)):u32(t.value)&(UINT32_MAX>>(32-n*8)));};
        if(node.memory || t.kind==Op::Lea)address(node,i);
        if(node.atomic){atomic(node,i);return;}
        if(t.vectorOp()){vector(node);return;}
        if(node.stack || t.kind==Op::Indirect){
            if(t.kind==Op::Indirect){
                if(t.big)load(b,file,t.b*8);else readMem(b,8);
            }
            if(node.stack){
                if(node.write){
                    if(t.kind==Op::PushReg)load(a,file,t.a*8);
                    else{
                        load(a,file,offsetof(Registers,ip));
                        emit(0x91000000|((node.at+t.length)<<10)|(a<<5)|a);
                    }
                    writeMem(a,8);
                }else readMem(a,8);
                if(node.part+1==node.span && !(t.kind==Op::PopReg && t.a==SP)){
                    load(tmp,file,SP*8);
                    emit((node.write?0xd1000000u:0x91000000u)|((node.span*8)<<10)|(tmp<<5)|tmp);
                    save(tmp,SP*8,8);
                }
                if(!node.write)save(a,t.kind==Op::Return?offsetof(Registers,ip):t.a*8,8);
            }
            if(t.kind==Op::Indirect)save(b,offsetof(Registers,ip),8);
            return;
        }
        switch(t.kind){
            case Op::Cond:case Op::Jump:case Op::Nop:return;
            case Op::Lea:
                if(n==4)extract(ptr,ptr,0,32);
                saveA(ptr);return;
            case Op::Store:writeMem(input(a,t.a),n);return;
            case Op::StoreLiteral:lit(a);writeMem(a,n);return;
            case Op::BitScan:{
                // Match the interpreter's zero-input policy, including the
                // upper 32 bits of the original destination.
                unsigned src=a,wide=n==8?0x80000000u:0;
                if(node.memory)readMem(a,n);else src=input(a,t.b);
                binary(wide|0x6b000000,zr,src,zr);
                if(!t.fn)emit(wide|0x5ac00000|(src<<5)|result); // RBIT
                emit(wide|0x5ac01000|((t.fn?src:result)<<5)|result); // CLZ
                if(t.fn){
                    literal(tmp,n*8-1);
                    binary(0x4b000000,result,tmp,result);
                }
                auto old=gpr(t.a,b),d=output();
                emit(0x9a800000|(result<<16)|(old<<5)|d); // CSEL old, result, EQ
                if(node.flags){
                    cset(u,0);
                    emit(0x331a0000|(u<<5)|status); // BFI W13,W8,#6,#1
                }
                saveA(d);
                return;
            }
            case Op::Multiply:{
                if(t.fn)lit(a);else arg(a,t.a);
                if(node.memory)readMem(b,n);else arg(b,t.b);
                binary(n==8?0x9b007c00u:0x9b207c00u,result,a,b); // MUL or SMULL
                if(node.flags){
                    if(n==8){
                        binary(0x9b407c00,u,a,b); // SMULH
                        extract(v,result,63,1,true);
                    }else{
                        binary(0xaa000000,u,zr,result);
                        extract(v,result,0,32,true);
                    }
                    binary(0xeb000000,zr,u,v);
                    cset(u,1);
                    literal(tmp,CF|OF);
                    binary(0x0a200000,status,status,tmp);
                    binary(0x2a000000,status,status,u);
                    binary(0x2a000000,status,status,u,11);
                }
                if(n==4)extract(result,result,0,32);
                saveA(result);
                return;
            }
            case Op::Literal:{auto d=output();literal(d,t.constant());saveA(d);return;}
            case Op::Load:{auto d=output();readMem(d,n);saveA(d);return;}
            case Op::Mov:{
                // Copy at operand width, including the implicit zero-extension
                // of 32-bit MOV. Never alias two live architectural registers.
                auto d=output();arg(d,t.b);saveA(d);return;
            }
            case Op::MoveIf:{
                auto l=input(a,t.a),r=b;
                if(node.memory)readMem(b,n);else r=input(b,t.b);
                auto d=output();
                unsigned cc=condition(node,producer);
                emit((n==8?0x9a800000u:0x1a800000u)|(l<<16)|(cc<<12)|(r<<5)|d);
                saveA(d);return;
            }
            case Op::SetIf:
                cset(result,condition(node,producer));
                if(node.write)writeMem(result,1);else saveA(result);
                return;
            case Op::ByteSwap:
                arg(a,t.a);emit((n==8?0xdac00c00u:0x5ac00800u)|(a<<5)|result);
                saveA(result);return;
            case Op::Invert:
                arg(a,t.a);binary(n==8?0xaa200000u:0x2a200000u,result,zr,a);
                saveA(result);return;
            case Op::Extend:
                if(node.memory)readMem(a,n);else arg(a,t.b);
                if(t.fn&8)extract(a,a,0,8*n,true,t.big==8);
                save(a,8*t.a,8);return;
            case Op::Shift:{
                arg(a,t.a);
                unsigned wide=n==8?0x80000000u:0;
                unsigned skip=0;
                if(t.value<0){
                    load(b,file,CX*8,4);
                    if(node.flags)extract(b,b,0,n==8?6:5,false,false);
                    if(!t.fn)binary(0x4b000000,tmp,zr,b); // ROL is ROR by -CL
                    unsigned mode=t.fn==4?0:t.fn==5?1:t.fn==7?2:3;
                    binary(wide|0x1ac02000|(mode<<10),result,a,t.fn?b:tmp);
                }else if(t.fn<2){
                    binary(wide|0x2ac00000u,result,zr,a,t.fn?t.value:n*8-t.value);
                }else if(t.fn==4)lsl(result,a,t.value,n==8);
                else extract(result,a,t.value,8*n-t.value,t.fn==7,n==8);
                saveA(result);
                if(!node.flags)return;
                // A zero-count 32-bit operation still zero-extends the
                // destination, but must leave all incoming flags intact.
                if(t.value<0){skip=out.used;emit(0);}
                if(t.fn<2){
                    extract(u,result,8*n-1,1);
                    extract(v,result,t.fn?8*n-2:0,1);
                    literal(tmp,CF|OF);
                    binary(0x0a200000,status,status,tmp);
                    binary(0x2a000000,status,status,t.fn?u:v);
                    binary(0x4a000000,u,u,v);
                    binary(0x2a000000,status,status,u,11);
                }else{
                    extract(v,status,4,1);
                    flags(node,false,false);
                    binary(0x2a000000,status,status,v,4);
                    if(t.value<0){
                        if(t.fn==4)binary(0x4b000000,tmp,zr,b);
                        else emit(0x51000400|(b<<5)|tmp);
                        binary(wide|0x1ac02400,u,a,tmp);
                        extract(u,u,0,1);
                    }else extract(u,a,t.fn==4 ? 8*n-t.value : t.value-1,1);
                    binary(0x2a000000,status,status,u);
                    if(t.fn!=7){
                        extract(v,t.fn==4?result:a,8*n-1,1);
                        if(t.fn==4)binary(0x4a000000,v,v,u);
                        binary(0x2a000000,status,status,v,11);
                    }
                }
                if(skip)out.patch(skip,0x34000000|(((out.used-skip)/4)<<5)|b); // CBZ
                return;
            }
            default:break;
        }
        bool test=t.kind==Op::Test || t.kind==Op::TestMem || t.kind==Op::TestBits || t.kind==Op::TestBitsMem;
        unsigned fn=test?4:t.fn;
        if(t.kind==Op::Binary && t.a==t.b && (fn==5 || fn==6 || fn==7)){
            // XOR/SUB of a register with itself has a known result even
            // when an earlier value of that register has never been loaded.
            if(fn!=7){auto d=output();literal(d,0);saveA(d);}
            if(node.flags)literal(status,ZF|PF);
            return;
        }
        bool sub=fn==7 || fn==5 || fn==3,arithmetic=sub || fn==0 || fn==2;
        unsigned l=a,r=b;
        int imm=-1;
        u32 mask=~0u;
        if(node.memory && t.kind!=Op::BinaryFromMem)readMem(a,n);
        else l=input(a,t.a);
        switch(t.kind){
            case Op::Immediate:case Op::ImmediateMem:case Op::TestBits:case Op::TestBitsMem:
                if(arithmetic && !node.consumesCarry && n>=4 && u32(t.value)<4096)imm=t.value;
                else {
                    if(!arithmetic && n>=4)mask=bitMask(u64(i64(t.value)),n*8);
                    if(mask==~0u)lit(b);
                }
                break;
            case Op::BinaryToMem:case Op::TestMem:r=input(b,t.a);break;
            case Op::IncMem:case Op::IncDec:
                if(n>=4)imm=1;else literal(b,1);
                break;
            case Op::Negate:r=l;l=zr;break;
            case Op::BinaryFromMem:readMem(b,n);break;
            case Op::Binary:case Op::Test:r=input(b,t.b);break;
            default:out.good=false;return;
        }
        bool store=!test && fn!=7;
        unsigned d=store && !node.write?output():result;
        if(arithmetic){
            unsigned width=n==8?0x80000000:0;
            u32 inst=width|(sub?0x6b000000:0x2b000000);
            if(node.consumesCarry){
                extract(tmp,status,0,1);
                // ADCS consumes C, SBCS consumes !C as the borrow.
                if(sub)binary(0x6b000000,zr,zr,tmp);
                else emit(0x7100041f|(tmp<<5)); // CMP W7,1
                binary(width|(sub?0x7a000000u:0x3a000000u),d,l,r);
            }else if(n<4){
                unsigned amount=32-8*n;
                lsl(tmp,l,amount,false);
                binary(inst,d,tmp,r,amount);
                extract(d,d,amount,8*n);
            }else if(imm>=0){
                emit(width|(sub?0x71000000:0x31000000)|(unsigned(imm)<<10)|(l<<5)|d);
            }else binary(inst,d,l,r);
        }else if(mask!=~0u){
            u32 op=fn==1?0x32000000:fn==4?0x12000000:0x52000000;
            emit((n==8?0x80000000u:0)|op|mask|(l<<5)|d);
        }else {
            u32 op=fn==1?0x2a000000:fn==4?0x0a000000:0x4a000000;
            binary(n==8?op|0x80000000u:op,d,l,r);
        }
        if(node.flags)flags(node,arithmetic,sub,l,r,d,imm);
        if(store){
            if(node.write)writeMem(d,n);
            else saveA(d);
        }
    }
    void generate(const Translator::Plan& p){
        shared=p.shared;
        unsigned entry=out.used;
        emit(0xd503245f); // BTI c
        // No other core is running and every store rejects this code
        // page, including virtual aliases. All memory and forward-branch
        // exits still return the exact prefix, even on a later iteration.
        repeat=!shared && p.count>=2 && p.jump==-i32(p.length) &&
               (p.nodes[p.count-1].insn.kind==Op::Cond ||
                p.nodes[p.count-1].insn.kind==Op::Jump);
        // An indirect thunk or RET is often the sole instruction. Its
        // memory and stack guards already use the exact prefix ABI.
        out.edge=!repeat && (p.count>=2 || (p.condition && !shared));
        if(out.edge){
            freeRegs&=~((1u<<edge)|(1u<<balance));
            binary(0xaa000000,edge,zr,4);
            binary(0x2a000000,balance,zr,3);
        }else if(repeat){
            freeRegs&=~((1u<<credit)|(1u<<repeats));
            binary(0x2a000000,credit,zr,3); // W3: remaining instruction credit
            literal(repeats,0);
        }
        load(status,file,offsetof(Registers,flags),4);
        if(out.edge){
            if(out.used-entry!=Translator::Buffer::edgeOffset){out.good=false;return;}
            emit(0xd503249f); // BTI j
        }
        unsigned head=out.used;
        Nzcv producer=Nzcv::None;
        for(unsigned i=0;i<p.count && out.good;++i){
            producer=previous;
            op(p.nodes[i],i);
        }
        spill();
        unsigned cc=0;
        if(p.condition && p.condition<17){
            cc=condition(p.nodes[p.count-1],producer);
            cset(u,cc);
            // BFI W13,W8,#15,#1: explicitly replace, never rely on the
            // state of a reserved guest flag. Neither op modifies NZCV.
            emit(0x33110000|(u<<5)|status);
        }
        if(repeat){
            // Keep the arithmetic status in W13. The loop overwrites host
            // NZCV, never the guest flags. Reload live-ins at the next head.
            if(p.condition!=17)
                emit(0x54000000|(5u<<5)|(cc^1)); // B.!cc finish
            emit(0x71000000|(p.count<<10)|(credit<<5)|credit); // SUBS
            emit(0x54000003|(3u<<5)); // B.LO finish
            emit(0x11000400|(repeats<<5)|repeats);
            emit(0x14000000|(((head-out.used)>>2)&0x03ffffff));
        }
        if(out.edge)tail(p);
        finish(p.count,p.length);
        unsigned last=~0u,target=0;
        for(unsigned i=0;i<nExit && out.good;++i){
            auto e=exits[i];
            if(e.count!=last){
                target=out.used;
                last=e.count;
                // A taken forward branch includes itself in the prefix;
                // a failed memory guard excludes the faulting operation.
                unsigned at=(e.count&Translator::taken)?(e.count&127)-1:e.count;
                const auto& state=before[at];
                pending=state.gprs;
                dirty=state.vectors;
                host=state.homes;
                spill();
                finish(e.count,e.offset);
            }
            unsigned entryPoint=target;
#ifdef LAYER_CPU_PROFILE
            // Cold failure veneers only. Overwrite W13 bits 12..14,
            // outside mathFlags, preserving the terminal Jcc bit and
            // repeat credit. The regular build keeps shared stubs.
            if(e.reason){
                entryPoint=out.used;
                literal(tmp,e.reason);
                emit(0x33140800|(tmp<<5)|status); // BFI W13,W7,#12,#3
                emit(0x14000000|(((target-out.used)>>2)&0x03ffffff));
            }
#endif
            out.patch(e.at,0x54000000|(((entryPoint-e.at)/4)<<5)|e.condition);
        }
        for(unsigned i=0;i<nRead && out.good;++i)fixup(reads[i]);
    }
};
} // namespace layer

bool Translator::a64(const Plan& p,Buffer& code,bool allowLse){
    A64 emitter{code};
    emitter.lse=allowLse && haveLse();
    emitter.generate(p);
    return code.good;
}
} // namespace layer

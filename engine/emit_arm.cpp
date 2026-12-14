#include "translate.h"
#include <cstddef>

namespace layer {
namespace {
// AAPCS64 leaf: x0 = registers, x1 = data page slots, x2 = current tag.
// Only caller-saved integer registers are used, leaving platform x18 alone.
struct A64 {
    using Op=Translator::Op;
    using Node=Translator::Node;
    static constexpr unsigned file=0,table=1,token=2,a=3,b=4,result=5,ptr=6,
        tmp=7,u=8,v=9,status=13,zr=31;
    Translator::Buffer& out;
    struct Exit {unsigned at,count,offset,condition;};
    std::array<Exit,3*Translator::limit> exits{};
    unsigned nExit=0;
    bool shared=false;

    void emit(u32 ins){out.word(ins);}
    void literal(unsigned reg,u64 value){
        emit(0xd2800000|((value&65535)<<5)|reg);
        for(unsigned i=1;i<4;++i){
            u32 imm=(value>>(i*16))&65535;
            if(imm)emit(0xf2800000|(i<<21)|(imm<<5)|reg);
        }
    }
    static unsigned size(unsigned bytes){return std::countr_zero(bytes)<<30;}
    void load(unsigned d,unsigned base,unsigned offset,unsigned n=8){
        emit(0x39400000|size(n)|((offset/n)<<10)|(base<<5)|d);
    }
    void save(unsigned d,unsigned offset,unsigned n){
        if(n==4)n=8;
        emit(0x39000000|size(n)|((offset/n)<<10)|(file<<5)|d);
    }
    void readMem(unsigned d,unsigned n){
        // LDAR/STLR need alignment on shared memory. A single CPU can use
        // ordinary LDR/STR for packed data within a validated RAM page.
        emit((shared?0x08dffc00u:0x39400000u)|size(n)|(ptr<<5)|d);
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
    void bail(unsigned condition,unsigned count,unsigned offset){
        if(nExit>=exits.size()){out.good=false;return;}
        exits[nExit++]={out.used,count,offset,condition};
        emit(0);
    }
    void finish(unsigned count,unsigned offset){
        literal(tmp,(offset<<8)|count);
        binary(0x2a000000,0,tmp,status,16);
        emit(0xd65f03c0); // RET
    }
    void address(const Node& node,unsigned i) {
        auto& t=node.insn;
        if(node.part){
            emit((node.write?0xd1000000u:0x91000000u)|(8<<10)|(ptr<<5)|ptr);
            return;
        }
        if(node.stack)load(ptr,file,8*SP);
        else if(t.b<16)load(ptr,file,t.b*8);
        else if(t.b==17)load(ptr,file,offsetof(Registers,ip));
        else literal(ptr,0);
        if(!node.stack && t.index<16){
            load(tmp,file,t.index*8);
            binary(0x8b000000,ptr,ptr,tmp,t.scale);
        }
        i64 disp=node.stack?(node.write?-8:0):i64(t.disp)+(t.b==17?i64(node.at+t.length):0);
        if(disp){
            u32 absolute=u32(disp<0?-disp:disp);
            if(absolute<4096)
                emit((disp<0?0xd1000000u:0x91000000u)|(absolute<<10)|(ptr<<5)|ptr);
            else {
                literal(tmp,absolute);
                binary(disp<0?0xcb000000:0x8b000000,ptr,ptr,tmp);
            }
        }
        if(!node.memory)return;
        if(!node.stack && t.segment){
            load(tmp,file,t.segment==0x64?offsetof(Registers,fs):offsetof(Registers,gs));
            binary(0x8b000000,ptr,ptr,tmp);
        }
        bool aligned=shared || node.stack;
        if(t.width>1 && aligned){
            extract(tmp,ptr,0,std::countr_zero(unsigned(t.width)));
            binary(0xeb000000,zr,tmp,zr);
            bail(1,i,node.at);
        }
        extract(tmp,ptr,12,std::countr_zero(fastPages));
        binary(0x8b000000,tmp,table,tmp,4);
        if(node.write)emit(0x91400000|((fastPages*sizeof(FastPage)/4096)<<10)|(tmp<<5)|tmp);
        extract(u,ptr,12,52);
        binary(0xaa000000,u,token,u,12);
        load(v,tmp,0);
        binary(0xeb000000,zr,v,u);
        bail(1,i,node.at);
        load(v,tmp,offsetof(FastPage,host));
        if(node.write){
            load(u,file,offsetof(Registers,code));
            binary(0xeb000000,zr,v,u);
            bail(0,i,node.at);
        }
        extract(ptr,ptr,0,12);
        if(t.width>1 && !aligned){
            emit(0xf100001f|((4096-t.width)<<10)|(ptr<<5));
            bail(8,i,node.at);
        }
        if(node.span>1){
            unsigned bound=node.write?8*(node.span-1):4096-8*node.span;
            emit(0xf100001f|(bound<<10)|(ptr<<5));
            bail(node.write?3:8,i,node.at);
        }
        binary(0x8b000000,ptr,v,ptr);
    }

    // C and V must be consumed before the zero test. Subtraction inverts
    // carry between ARM and x86. PF is parity of the low byte only.
    void flags(unsigned n,bool arithmetic,bool subtract,bool preserveCarry){
        if(arithmetic){
            if(preserveCarry)extract(status,status,0,1);
            else cset(status,subtract?3:2);
            cset(u,6);
            binary(0x2a000000,status,status,u,11);
            binary(0x4a000000,u,a,b);
            binary(0x4a000000,u,u,result);
            extract(u,u,4,1);
            binary(0x2a000000,status,status,u,4);
        }else literal(status,0);
        binary(0xeb000000,zr,result,zr);
        cset(u,0);
        binary(0x2a000000,status,status,u,6);
        extract(u,result,n*8-1,1);
        binary(0x2a000000,status,status,u,7);
        binary(0x4a400000,u,result,result,4);
        binary(0x4a400000,u,u,u,2);
        binary(0x4a400000,u,u,u,1);
        emit(0x52000000|(u<<5)|u); // EOR W8,W8,#1
        extract(u,u,0,1);
        binary(0x2a000000,status,status,u,2);
    }
    void vector(const Node& node) {
        const auto& t=node.insn;
        unsigned left=offsetof(Registers,xmm)+16*t.a;
        unsigned right=offsetof(Registers,xmm)+16*t.b;
        static_assert(offsetof(Registers,xmm)%16==0);
        if(node.memory && shared){
            // Match the interpreter's pair of naturally aligned 64-bit
            // ordered transfers when other CPUs can touch the same RAM.
            for(unsigned j:{0u,8u}){
                if(j)emit(0x91000000|(8<<10)|(ptr<<5)|ptr);
                if(node.write){load(a,file,left+j);writeMem(a,8);}
                else{readMem(a,8);save(a,left+j,8);}
            }
            return;
        }
        if(t.kind==Op::XmmMask){
            // Compress the sign bits of each group of eight bytes into
            // the high byte of a product, then join both halves.
            literal(tmp,0x8080808080808080ull);
            literal(u,0x0002040810204081ull);
            for(unsigned j:{0u,8u}){
                load(a,file,right+j);
                binary(0x8a000000,a,a,tmp);
                binary(0x9b007c00,a,a,u);
                extract(j?b:result,a,56,8);
            }
            binary(0x2a000000,result,result,b,8);
            save(result,t.a*8,8);
            return;
        }
        auto read=[&](unsigned d,unsigned src,unsigned off){
            emit(0x3dc00000|((off/16)<<10)|(src<<5)|d);
        };
        auto write=[&](unsigned dst,unsigned off){
            emit(0x3d800000|((off/16)<<10)|(dst<<5));
        };
        if(t.kind==Op::XmmLoad){
            if(node.memory)read(0,ptr,0);else read(0,file,right);
        }else{
            read(0,file,left);
            if(t.kind==Op::XmmStore){
                if(node.memory)write(ptr,0);else write(file,right);
                return;
            }
            read(1,file,right);
            // EOR / CMEQ / UMIN V0.16B,V0.16B,V1.16B
            emit(t.kind==Op::XmmXor?0x6e211c00:t.kind==Op::XmmEqual?0x6e218c00:0x6e216c00);
        }
        write(file,left);
    }
    unsigned condition(const Node& node){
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
    void op(const Node& node,unsigned i){
        auto& t=node.insn;
        unsigned n=t.width;
        if(node.branchMask){
            bail(condition(node),(i+1)|Translator::taken,node.at+t.length+t.value);
            return;
        }
        auto arg=[&](unsigned d,unsigned reg){load(d,file,node.offset(reg),n);};
        auto saveA=[&](unsigned d){save(d,node.offset(t.a),n);};
        auto lit=[&](unsigned d){literal(d,n==8?u64(i64(t.value)):u32(t.value)&(UINT32_MAX>>(32-n*8)));};
        if(node.memory || t.kind==Op::Lea)address(node,i);
        if(n==16){vector(node);return;}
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
            case Op::Store:arg(a,t.a);writeMem(a,n);return;
            case Op::StoreLiteral:lit(a);writeMem(a,n);return;
            case Op::Literal:literal(a,t.constant());saveA(a);return;
            case Op::Load:readMem(a,n);saveA(a);return;
            case Op::Mov:arg(a,t.b);saveA(a);return;
            case Op::MoveIf:{
                arg(a,t.a);
                if(node.memory)readMem(b,n);else arg(b,t.b);
                unsigned cc=condition(node);
                emit((n==8?0x9a800000u:0x1a800000u)|(a<<16)|(cc<<12)|(b<<5)|result);
                saveA(result);return;
            }
            case Op::SetIf:
                cset(result,condition(node));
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
            case Op::Shift:
                arg(a,t.a);
                if(t.fn<2){
                    binary(n==8?0xaac00000u:0x2ac00000u,result,zr,a,t.fn?t.value:n*8-t.value);
                    saveA(result);
                    if(node.flags){
                        extract(u,result,8*n-1,1);
                        extract(v,result,t.fn?8*n-2:0,1);
                        literal(tmp,CF|OF);
                        binary(0x0a200000,status,status,tmp);
                        binary(0x2a000000,status,status,t.fn?u:v);
                        binary(0x4a000000,u,u,v);
                        binary(0x2a000000,status,status,u,11);
                    }
                    return;
                }
                if(t.fn==4)lsl(result,a,t.value,n==8);
                else extract(result,a,t.value,8*n-t.value,t.fn==7,n==8);
                saveA(result);
                if(node.flags){
                    extract(v,status,4,1);
                    flags(n,false,false,false);
                    binary(0x2a000000,status,status,v,4);
                    extract(u,a,t.fn==4 ? 8*n-t.value : t.value-1,1);
                    binary(0x2a000000,status,status,u);
                    if(t.fn!=7){
                        extract(v,t.fn==4?result:a,8*n-1,1);
                        if(t.fn==4)binary(0x4a000000,v,v,u);
                        binary(0x2a000000,status,status,v,11);
                    }
                }
                return;
            default:break;
        }
        bool test=t.kind==Op::Test || t.kind==Op::TestMem || t.kind==Op::TestBits || t.kind==Op::TestBitsMem;
        if(node.memory && t.kind!=Op::BinaryFromMem)readMem(a,n);
        else arg(a,t.a);
        switch(t.kind){
            case Op::Immediate:case Op::ImmediateMem:case Op::TestBits:case Op::TestBitsMem:lit(b);break;
            case Op::BinaryToMem:case Op::TestMem:arg(b,t.a);break;
            case Op::IncMem:case Op::IncDec:literal(b,1);break;
            case Op::Negate:binary(0xaa000000,b,zr,a);literal(a,0);break;
            case Op::BinaryFromMem:readMem(b,n);break;
            case Op::Binary:case Op::Test:arg(b,t.b);break;
            default:out.good=false;return;
        }
        unsigned fn=test?4:t.fn;
        bool sub=fn==7 || fn==5 || fn==3,arithmetic=sub || fn==0 || fn==2;
        if(arithmetic){
            unsigned width=n==8?0x80000000:0;
            u32 inst=width|(sub?0x6b000000:0x2b000000);
            if(node.consumesCarry){
                extract(tmp,status,0,1);
                // ADCS consumes C, SBCS consumes !C as the borrow.
                if(sub)binary(0x6b000000,zr,zr,tmp);
                else emit(0x7100041f|(tmp<<5)); // CMP W7,1
                binary(width|(sub?0x7a000000u:0x3a000000u),result,a,b);
            }else if(n<4){
                unsigned amount=32-8*n;
                lsl(tmp,a,amount,false);
                binary(inst,result,tmp,b,amount);
                extract(result,result,amount,8*n);
            }else binary(inst,result,a,b);
        }else {
            binary(fn==1?0xaa000000:fn==4?0x8a000000:0xca000000,result,a,b);
        }
        if(node.flags)flags(n,arithmetic,sub,node.preserveCarry);
        if(!test && fn!=7){
            if(node.write)writeMem(result,n);
            else saveA(result);
        }
    }
    void generate(const Translator::Plan& p){
        shared=p.shared;
        emit(0xd503245f); // BTI c
        load(status,file,offsetof(Registers,flags),4);
        for(unsigned i=0;i<p.count && out.good;++i)op(p.nodes[i],i);
        finish(p.count,p.length);
        unsigned last=~0u,target=0;
        for(unsigned i=0;i<nExit && out.good;++i){
            auto e=exits[i];
            if(e.count!=last){target=out.used;last=e.count;finish(e.count,e.offset);}
            out.patch(e.at,0x54000000|(((target-e.at)/4)<<5)|e.condition);
        }
    }
};
} // namespace layer

bool Translator::a64(const Plan& p,Buffer& code){
    A64 emitter{code};
    emitter.generate(p);
    return code.good;
}
} // namespace layer

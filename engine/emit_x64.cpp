#include "translate.h"
#include <cstddef>

namespace layer {
namespace {
// Leaf functions only. RCX points at Registers, RDX at the verified page
// cache and R8 holds its generation/privilege tag. R11 keeps the last flags.
// RAX, R9 and R10 are scratch on both the Windows and SysV ABIs.
struct X64 {
    using Node=Translator::Node;
    using Op=Translator::Op;
    Translator::Buffer& out;
    static constexpr int a=0,file=1,table=2,token=8,b=9,ptr=10,status=11;
    static constexpr int direct=-1;
    struct Exit {unsigned at,count,offset;};
    std::array<Exit,3*Translator::limit> exits{};
    unsigned nExit=0;
    bool shared=false;
    bool nativeFlags=false;

    void byte(unsigned v){out.byte(v);}
    void word(u32 v){out.word(v);}
    void rex(unsigned width,int reg,int base){
        unsigned v=0x40 | (width==8?8:0) | ((reg>>3)<<2) | (base>>3);
        if(v!=0x40 || (width==1 && (reg>=4 || base>=4)))byte(v);
    }

    // The only memory bases admitted here are selected by the compiler.
    // Only decoded, allowlisted operations select opcodes. Control-flow
    // displacements within the generated code are patched by the emitter.
    void ins(unsigned op,unsigned width,int reg,int base,int disp=direct){
        if(width==2)byte(0x66);
        rex(width,reg,base);
        if(op>255)byte(op>>8);
        byte(op);
        unsigned mode=disp==direct?3:disp==0?0:disp<128?1:2;
        byte((mode<<6)|((reg&7)<<3)|(base&7));
        if(mode==1)byte(disp);
        if(mode==2)word(disp);
    }

    void copy(int to,int from,unsigned n=8){ins(0x89,n,from,to);}
    void literal(int to,u64 value){
        bool full=value>UINT32_MAX;
        rex(full?8:4,0,to);
        byte(0xb8+(to&7));word(u32(value));
        if(full)word(u32(value>>32));
    }
    void load(int reg,int base,int off,unsigned n,bool sign=false){
        if(n<=2)ins((sign?0xfbe:0xfb6)+(n==2),sign?8:4,reg,base,off);
        else if(n==4 && sign)ins(0x63,8,reg,base,off);
        else ins(0x8b,n,reg,base,off);
    }
    void save(int reg,int base,int off,unsigned n){
        ins(n==1?0x88:0x89,n,reg,base,off);
    }
    void imm(unsigned fn,int target,u32 value,unsigned n=8){
        ins(0x81,n,fn,target);word(value);
    }
    void shift(unsigned fn,int target,unsigned value,unsigned n=8){
        ins(0xc1,n,fn,target);byte(value);
    }
    void branch(unsigned cc,unsigned count,unsigned offset){
        byte(0x0f);byte(0x80|cc);
        if(nExit>=exits.size()){out.good=false;return;}
        exits[nExit++]={out.used,count,offset};
        word(0);
    }
    void bail(bool equal,unsigned count,unsigned offset){branch(equal?4:5,count,offset);}
    void finish(unsigned count,unsigned offset){
        copy(a,status,4);
        shift(4,a,16,4);
        imm(1,a,(offset<<8)|count,4);
        byte(0xc3);
    }

    void address(const Node& node,unsigned i) {
        const auto& t=node.insn;
        if(node.continuation){
            if(node.delta)imm(0,ptr,u32(node.delta));
            return;
        }
        if(node.part){
            imm(0,ptr,node.write?u32(-8):8);
            return;
        }
        if(node.stack)load(ptr,file,SP*8,8);
        else if(t.b<16)load(ptr,file,t.b*8,8);
        else if(t.b==17)load(ptr,file,offsetof(Registers,ip),8);
        else literal(ptr,0);
        if(!node.stack && t.index<16){
            load(b,file,t.index*8,8);
            if(t.scale)shift(4,b,t.scale);
            ins(0x01,8,b,ptr);
        }
        i64 disp=node.stack?(node.write?-8:0):i64(t.disp)+(t.b==17?i64(node.at+t.length):0);
        if(disp>INT32_MAX){literal(b,u64(disp));ins(0x01,8,b,ptr);}
        else if(disp)imm(0,ptr,u32(disp));
        if(!node.memory)return;
        if(!node.stack && t.segment)
            ins(0x03,8,ptr,file,t.segment==0x64?offsetof(Registers,fs):offsetof(Registers,gs));
        // A single worker can read packed data directly if the entire
        // operation lies inside the validated page. Preserve natural
        // alignment for parallel accesses and grouped stack operations.
        bool aligned=shared || node.stack || node.atomic;
        if(t.width>1 && aligned){
            ins(0xf7,4,0,ptr);word(t.width-1);
            bail(false,i,node.at);
        }
        copy(b,ptr,4);imm(4,b,4095,4);
        if(node.extent || (t.width>1 && !aligned)){
            auto off=b;
            if(node.before){
                copy(a,b,4);
                imm(5,a,node.before,4);
                off=a;
            }
            imm(7,off,4096-(node.extent?node.extent:t.width),4);
            branch(7,i,node.at);
        }
        if(node.span>1){
            imm(7,b,node.write?8*(node.span-1):4096-8*node.span,4);
            branch(node.write?2:7,i,node.at);
        }
        copy(a,ptr,4);shift(5,a,8,4);imm(4,a,(fastPages-1)*16,4);
        ins(0x01,8,table,a);
        imm(4,ptr,~4095u);ins(0x09,8,token,ptr);
        int half=node.write?fastPages*sizeof(FastPage):0;
        ins(0x39,8,ptr,a,half);
        bail(false,i,node.at);
        load(ptr,a,half+offsetof(FastPage,host),8);
        if(node.write){
            ins(0x39,8,ptr,file,offsetof(Registers,code));
            bail(true,i,node.at);
        }
        ins(0x01,8,b,ptr);
    }

    // SSE2 is part of the x86-64 host ABI. Keep the two volatile XMM
    // registers local to each operation, including early memory exits.
    void vector(const Node& node){
        const auto& t=node.insn;
        const unsigned left=offsetof(Registers,xmm)+16*t.a;
        const unsigned right=offsetof(Registers,xmm)+16*t.b;
        auto read=[&](int xmm,int base,unsigned off){
            byte(0xf3);ins(0xf6f,4,xmm,base,off);
        };
        auto write=[&](int base,unsigned off){
            byte(0xf3);ins(0xf7f,4,0,base,off);
        };
        if(t.kind==Op::XmmHalf){
            unsigned lane=left+(t.fn&4?8:0);
            if(node.write){load(a,file,lane,8);save(a,ptr,0,8);}
            else{
                if(node.memory)load(a,ptr,0,8);
                else load(a,file,right+(t.fn==0x12?8:0),8);
                save(a,file,lane,8);
            }
            return;
        }
        if(t.kind==Op::XmmFloat){
            read(0,file,left);
            byte(t.width==4?0xf3:0xf2);
            if(node.memory)ins(0xf00|t.fn,4,0,ptr,0);
            else ins(0xf00|t.fn,4,0,file,right);
            write(file,left);
            return;
        }
        if(t.kind==Op::XmmGprLoad || t.kind==Op::XmmLowLoad){
            if(node.memory)load(a,ptr,0,t.width);
            else load(a,file,t.kind==Op::XmmGprLoad?t.b*8:right,t.width);
            if(t.kind==Op::XmmLowLoad && t.fn)save(a,file,left,t.width);
            else{
                byte(0x66);ins(0xf6e,t.width,0,a); // MOVD/Q clears the upper lanes.
                write(file,left);
            }
            return;
        }
        if(t.kind==Op::XmmGprStore || t.kind==Op::XmmLowStore){
            load(a,file,left,t.width);
            if(node.memory)save(a,ptr,0,t.width);
            else if(t.kind==Op::XmmGprStore)save(a,file,t.b*8,8);
            else if(t.fn)save(a,file,right,t.width);
            else{
                byte(0x66);ins(0xf6e,8,0,a);
                write(file,right);
            }
            return;
        }
        if(node.memory && shared && (t.kind==Op::XmmLoad || t.kind==Op::XmmStore)){
            for(unsigned j:{0u,8u}){
                if(node.write){load(a,file,left+j,8);save(a,ptr,j,8);}
                else {load(a,ptr,j,8);save(a,file,left+j,8);}
            }
            return;
        }
        if(t.kind==Op::XmmMask){
            read(0,file,right);
            byte(0x66);ins(0xfd7,4,a,0);
            save(a,file,t.a*8,8);
            return;
        }
        if(t.kind==Op::XmmShift){
            read(0,file,left);
            byte(0x66);
            ins(t.big==16?0xf71:t.big==32?0xf72:0xf73,4,t.fn,0);
            byte(t.value);
        }else if(t.kind==Op::XmmLoad){
            if(node.memory)read(0,ptr,0);else read(0,file,right);
        }else{
            if(t.kind==Op::XmmStore || (t.fn!=0x5b && t.fn!=0x70))read(0,file,left);
            if(t.kind==Op::XmmStore){
                if(node.memory)write(ptr,0);else write(file,right);
                return;
            }
            if(t.kind!=Op::XmmPacked){out.good=false;return;}
            if(!node.memory)read(1,file,right);
            else if(!shared)read(1,ptr,0);
            else{
                byte(0xf3);ins(0xf7e,4,1,ptr,0);
                ins(0xf16,4,1,ptr,8); // MOVQ + MOVHPS, matching the two shared reads.
            }
            // The decoder admits only SSE2 register arithmetic here. Guest
            // addressing and prefixes never reach the host instruction.
            if(t.fn!=0xc6 && (t.fn>=0x60 || t.value))byte(0x66);
            ins(0xf00|t.fn,4,0,1);
            if(t.fn==0x70 || t.fn==0xc6)byte(t.value);
        }
        write(file,left);
    }
    void condition(const Node& node,int scratch){
        int source=status;
        if(node.insn.fn>=12){
            copy(scratch,status,4);
            shift(5,scratch,4,4);
            imm(4,scratch,SF,4);
            ins(0x31,4,status,scratch);
            source=scratch;
        }
        ins(0xf7,4,0,source);word(node.conditionMask());
    }

    void op(const Node& node,unsigned i){
        const auto& t=node.insn;
        unsigned n=t.width;
        // A register move or conditional branch immediately after arithmetic
        // can still use the host flags. Never carry them over a page guard.
        bool reuse=nativeFlags && !node.memory;
        nativeFlags=false;
        if(node.branchMask){
            if(!reuse)condition(node,a);
            branch(reuse?t.fn:(t.fn&1?4:5),(i+1)|Translator::taken,node.at+t.length+t.value);
            return;
        }
        if(node.memory || t.kind==Op::Lea)address(node,i);
        if(t.vectorOp()){vector(node);return;}
        if(node.stack || t.kind==Op::Indirect){
            if(t.kind==Op::Indirect){
                if(t.big)load(b,file,t.b*8,8);else load(b,ptr,0,8);
            }
            if(node.stack){
                if(node.write){
                    if(t.kind==Op::PushReg)load(a,file,t.a*8,8);
                    else {
                        load(a,file,offsetof(Registers,ip),8);
                        imm(0,a,node.at+t.length);
                    }
                    save(a,ptr,0,8);
                }else load(a,ptr,0,8);
                if(node.part+1==node.span && !(t.kind==Op::PopReg && t.a==SP)){
                    ins(0x81,8,node.write?5:0,file,SP*8);word(node.span*8);
                }
                if(!node.write)save(a,file,t.kind==Op::Return?offsetof(Registers,ip):8*t.a,8);
            }
            if(t.kind==Op::Indirect)save(b,file,offsetof(Registers,ip),8);
            return;
        }
        auto saveA=[&](int src){save(src,file,node.offset(t.a),n==4?8:n);};
        auto arg=[&](int dst,int reg){load(dst,file,node.offset(reg),n);};
        if(node.atomic){
            // Only naturally aligned, writable, non-code RAM reaches here.
            // Always use the hardware atomic, even in a one-worker slice.
            if(t.kind==Op::LockedCompare){
                arg(a,AX);
                arg(b,t.a);
                byte(0xf0);ins(0xfb1,n,b,ptr,0);
                // On success the full guest RAX must survive a 32-bit CAS.
                ins(0xf44,8,a,file,AX*8); // CMOVE RAX,[RCX]
                save(a,file,AX*8,8);
            }else{
                arg(a,t.a);
                if(t.kind==Op::Exchange)ins(0x87,n,a,ptr,0);
                else{byte(0xf0);ins(0xfc1,n,a,ptr,0);}
                saveA(a);
            }
            if(node.flags){byte(0x9c);byte(0x41);byte(0x5b);}
            return;
        }
        switch(t.kind){
            case Op::Nop:case Op::Cond:case Op::Jump:return;
            case Op::Mov:arg(a,t.b);saveA(a);return;
            case Op::MoveIf:
                arg(a,t.a);
                if(node.memory)load(b,ptr,0,n);else arg(b,t.b);
                if(!reuse)condition(node,ptr);
                ins(reuse?0xf40+t.fn:((t.fn&1)?0xf44:0xf45),n,a,b);
                saveA(a);return;
            case Op::SetIf:
                if(!reuse)condition(node,a);
                ins(reuse?0xf90+t.fn:((t.fn&1)?0xf94:0xf95),1,0,a);
                if(node.write)save(a,ptr,0,1);else saveA(a);
                return;
            case Op::ByteSwap:
                arg(a,t.a);if(n==8)byte(0x48);byte(0x0f);byte(0xc8);saveA(a);return;
            case Op::Invert:
                arg(a,t.a);ins(n==1?0xf6:0xf7,n,2,a);saveA(a);return;
            case Op::Literal:literal(a,t.constant());saveA(a);return;
            case Op::Lea:
                if(n==4)copy(ptr,ptr,4);
                saveA(ptr);return;
            case Op::Load:load(a,ptr,0,n);saveA(a);return;
            case Op::Store:arg(a,t.a);save(a,ptr,0,n);return;
            case Op::StoreLiteral:literal(a,i64(t.value));save(a,ptr,0,n);return;
            case Op::BitScan:
                if(node.memory)load(b,ptr,0,n);else arg(b,t.b);
                ins(t.fn?0xfbd:0xfbc,n,a,b);
                ins(0xf44,8,a,file,t.a*8); // Preserve the entire register for a zero input.
                if(node.flags){
                    ins(0xf94,1,0,b); // SETZ
                    ins(0xfb6,4,b,b);
                    shift(4,b,6,4);
                    imm(4,status,~u32(ZF),4);
                    ins(9,4,b,status);
                }
                saveA(a);return;
            case Op::Multiply:{
                if(t.fn)literal(a,i64(t.value));else arg(a,t.a);
                if(node.memory)load(b,ptr,0,n);else arg(b,t.b);
                ins(0xfaf,n,a,b);
                saveA(a);
                // IMUL defines only OF and CF. The interpreter preserves
                // the remaining flags, including parity and auxiliary carry.
                if(node.flags){
                    ins(0xf90,1,0,b); // SETO
                    ins(0xfb6,4,b,b);
                    imm(4,status,~u32(CF|OF),4);
                    ins(9,4,b,status);
                    shift(4,b,11,4);
                    ins(9,4,b,status);
                }
                return;
            }
            case Op::Extend:
                if(node.memory)load(a,ptr,0,n,t.fn&8);
                else load(a,file,node.offset(t.b),n,t.fn&8);
                if(t.big==4 && (t.fn&8))copy(a,a,4);
                save(a,file,t.a*8,8);return;
            case Op::Shift:{
                arg(a,t.a);
                if(node.flags && t.fn==5)copy(b,a,n);
                if(t.value<0){
                    // CL aliases our file pointer. Restore it before any
                    // access to guest registers, including an ECX destination.
                    copy(ptr,file);
                    load(file,file,CX*8,4);
                    ins(0xd3,n,t.fn,a);
                    copy(file,ptr);
                }else shift(t.fn,a,t.value,n);
                if(node.flags){
                    if(t.fn>=4){
                        byte(0x9c);byte(0x41);byte(0x5a); // PUSHFQ / POP R10
                    }
                    unsigned skip=0;
                    if(t.value<0){
                        ins(0xf6,1,0,file,CX*8);byte(n*8-1);
                        byte(0x0f);byte(0x84);skip=out.used;word(0);
                    }
                    if(t.fn<2){
                        // Match LongCpu::shift even for multi-bit rotates,
                        // whose OF value differs between host processors.
                        copy(b,a,n);shift(5,b,n*8-1,n);
                        copy(ptr,a,n);
                        if(t.fn)shift(5,ptr,n*8-2,n);
                        imm(4,ptr,1,4);
                        imm(4,status,~u32(CF|OF),4);
                        ins(9,4,t.fn?b:ptr,status);
                        ins(0x31,4,ptr,b);
                        shift(4,b,11,4);ins(9,4,b,status);
                    }else{
                        imm(4,ptr,CF|ZF|PF|SF,4);
                        imm(4,status,AF,4);
                        ins(9,4,ptr,status);
                        if(t.fn!=7){
                            if(t.fn==4)copy(b,a,n);
                            shift(5,b,n*8-1,n);
                            if(t.fn==4){
                                ins(0x31,4,status,b);
                                imm(4,b,1,4);
                            }
                            shift(4,b,11,4);ins(9,4,b,status);
                        }
                    }
                    if(skip)out.patch(skip,out.used-skip-4);
                }
                saveA(a);
                return;
            }
            default:break;
        }
        bool test=t.kind==Op::Test || t.kind==Op::TestBits || t.kind==Op::TestMem ||
            t.kind==Op::TestBitsMem;
        if(node.memory && t.kind!=Op::BinaryFromMem)load(a,ptr,0,n);
        else arg(a,t.a);
        switch(t.kind){
            case Op::Immediate:case Op::ImmediateMem:case Op::TestBits:case Op::TestBitsMem:
                literal(b,n==8?u64(i64(t.value)):u32(t.value));break;
            case Op::Negate:copy(b,a,n==8?8:4);literal(a,0);break;
            case Op::BinaryFromMem:load(b,ptr,0,n);break;
            case Op::BinaryToMem:case Op::TestMem:arg(b,t.a);break;
            case Op::IncMem:case Op::IncDec:literal(b,1);break;
            case Op::Binary:case Op::Test:arg(b,t.b);break;
            default:out.good=false;return;
        }
        unsigned fn=test?4:t.fn;
        if(node.consumesCarry){
            ins(0xfba,4,4,status);byte(0); // BT R11D,0
        }
        ins((fn<<3)+(n!=1),n,b,a);
        if(node.flags){
            if(node.preserveCarry)copy(b,status,4);
            byte(0x9c); // PUSHFQ / POP R11, never load guest flags into host flags
            byte(0x41);byte(0x5b);
            if(node.preserveCarry){
                imm(4,status,~u32(CF),4);imm(4,b,CF,4);ins(9,4,b,status);
            }
            if(fn==1 || fn==4 || fn==6)imm(4,status,~unsigned(AF),4);
            else nativeFlags=!node.preserveCarry;
        }
        if(!test && fn!=7){
            if(node.write)save(a,ptr,0,n);
            else saveA(a);
        }
    }
    void emit(const Translator::Plan& p){
        shared=p.shared;
        // ENDBR64 is a no-op on non-CET processors.
        word(0xfa1e0ff3);
#ifndef _WIN32
        copy(token,2);copy(table,6);copy(file,7);
#endif
        load(status,file,offsetof(Registers,flags),4);
        for(unsigned i=0;i<p.count && out.good;++i)op(p.nodes[i],i);
        finish(p.count,p.length);
        unsigned last=~0u,target=0;
        for(unsigned i=0;i<nExit && out.good;++i){
            auto e=exits[i];
            if(e.count!=last){
                target=out.used;last=e.count;
                finish(e.count,e.offset);
            }
            out.patch(e.at,target-e.at-4);
        }
    }
};
} // namespace

bool Translator::x64(const Plan& p,Buffer& code){
    X64 emitter{code};
    emitter.emit(p);
    return code.good;
}
} // namespace layer

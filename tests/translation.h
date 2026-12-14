#pragma once
#include "translate.h"
#include <iostream>

namespace layer {
// Exercise emitted A64 functions inside Layer's ARM interpreter even on an
// x86 build host. The same decoded blocks run natively through the host ABI
// and one instruction at a time through the x86 reference path.
struct TranslationTest {
    static constexpr u32 guest=0x10100,data=0x31000,armCode=0x4000,armFile=0x8000,armTable=0x10000;
    std::unique_ptr<Machine> m1=std::make_unique<Machine>(4),m2=std::make_unique<Machine>(4),
        m3=std::make_unique<Machine>(4);
    LongCpu reference{*m1,guest,0},native{*m2,guest,0};
    Arm64 sim{*m3};
    u64 seed=0x1234cafeabcd;
    u64 random(){
        seed^=seed<<13;seed^=seed>>7;seed^=seed<<17;
        return seed;
    }
    void check(bool ok,const std::string& what){
        if(!ok)throw std::runtime_error(what);
    }

    u32 arm(const Translator::Plan& p,const Registers& initial,unsigned unmap=0){
        Translator::Buffer binary;
        check(Translator::a64(p,binary),"AArch64 generation");
        auto ram=m3->ram.data();
        std::memcpy(ram+armCode,binary.bytes.data(),binary.used);
        std::memcpy(ram+armFile,&initial,sizeof(initial));
        put64(ram+armFile+offsetof(Registers,code),Arm64::base+(guest&~4095));
        for(unsigned i=0;i<2;++i){
            auto* slot=ram+armTable+16*((data>>12)+i*fastPages);
            put64(slot,unmap&(1u<<i)?0:data+2);
            put64(slot+8,Arm64::base+data);
        }
        sim.x[0]=Arm64::base+armFile;
        sim.x[1]=Arm64::base+armTable;
        sim.x[2]=2;
        sim.x[30]=0;
        sim.pc=Arm64::base+armCode;
        for(unsigned i=0;sim.pc && i<2400;++i){
            u64 offset=sim.pc-(Arm64::base+armCode);
            check(offset<binary.used && !(offset&3),"A64 branch out of range");
            sim.last=le32(ram+armCode+offset);
            sim.here=sim.pc;
            sim.pc+=4;
            sim.step(sim.last);
        }
        check(!sim.pc,"A64 block did not return");
        return u32(sim.x[0]);
    }

    Translator::Plan workload(unsigned trial){
        Translator::Plan plan;
        auto* bytes=plan.source.data();
        unsigned pos=0;
        auto put=[&](unsigned v){bytes[pos++]=u8(v);};
        auto immediate=[&](unsigned n){for(unsigned j=0;j<n;++j)put(random());};
        if(trial>=4500){
            unsigned a=random()&15,b=random()&15,c=random()&15;
            auto sse=[&](u8 prefix,u8 opcode,unsigned dest,unsigned src,bool mem=false,int disp=0){
                if(prefix)put(prefix);
                if(dest>=8 || src>=8)put(0x40|(dest>>3)*4|(src>>3));
                put(0x0f);put(opcode);
                put((mem?0x40:0xc0)|((dest&7)<<3)|(src&7));
                if(mem)put(disp);
            };
            sse(0xf3,0x6f,a,SI,true,16);
            sse(0,0x10,c,SI,true,48);
            sse(0x66,0xef,a,b);
            sse(0x66,trial&1?0xda:0x74,a,c);
            sse(0x66,0x7f,a,b);
            sse(0x66,0xd7,(trial&1)?CX:10,b);
            sse(0xf3,0x7f,b,SI,true,96);
            put(0xeb);put(0);
            plan.shared=!(trial%8);
            check(plan.decode(pos+15) && plan.count==8 && plan.vectors,"SSE2 plan");
            return plan;
        }
        if(trial>=3500) {
            unsigned cc=trial&15;
            bool wide=trial&16,mem=trial&32;
            if(wide)put(0x48);
            put(0x0f);put(0x40+cc);put(mem?0x46:0xca);
            if(mem)put(32);
            put(0x0f);put(0x90+cc);put(mem?0x46:0xc4);
            if(mem)put(16);
            if(wide)put(0x48);
            put(trial&64?0x19:0x11);put(0xc2);
            if(wide)put(0x48);
            put(0x83);put(trial&128?0xd8:0xd0);put(trial);
            put(0x0f);put(0x90+cc);put(0xc3);
            put(0x70+cc);put(0x9a);
            check(plan.decode(pos+15) && plan.count==6,"conditional moves and carry");
            return plan;
        }
        if(trial>=3000){
            bool wide=trial&1;
            if(wide)put(0x48);
            put(0x0f);put(0xc8|(trial&3));
            for(unsigned k:{2u,3u}){
                if(wide)put(0x48);
                put(trial&2?0xf6:0xf7);
                put(0xc0|(k<<3)|((trial>>2)&7));
            }
            put(0x70|(trial&15));put(0x9a);
            check(plan.decode(pos+15) && plan.count==4,"unary plan");
            return plan;
        }
        if(trial>=2400){
            put(0x48);put(0xb8);immediate(8);
            put(0x64);put(0x48);put(0x8b);put(0x14);put(0x25);
            put(32);put(0);put(0);put(0);
            if(trial&2){put(0x48);put(0x01);put(0xd0);}
            if(trial&1)put(0x48);
            constexpr u8 rotations[]={0xe0,0xe8,0xf8,0xc0,0xc8};
            put(0xc1);put(rotations[trial%5]);
            put(1+(random()%(trial&1?63:31)));
            put(0x65);put(0x48);put(0x89);put(0x04);put(0x25);
            put(72);put(0);put(0);put(0);
            put(0x70|(trial&15));put(0x9a);
            check(plan.decode(pos+15) && plan.count==unsigned(5+!!(trial&2)),"TLS and shift plan");
            return plan;
        }
        if(trial>=2000){
            put(0x48);put(0xff);put(0xc0|(trial&1?8:0));
            put(0xff);put(0x46|(trial&2?8:0));put(0x20);
            put(0x51);put(0x52);put(0x50);
            put(0x59);put(0x58);put(0x5a);
            switch(trial%5){
                case 0: put(0xc3);break;
                case 1: put(0xe8);immediate(4);break;
                case 2: put(0xff);put(0xd4);break;
                case 3: put(0xff);put(0x66);put(8);break;
                default:put(0x54);put(0x5c);put(0xff);put(0xe0);break;
            }
            check(plan.decode(pos+15) && plan.count>=9,"stack plan");
            return plan;
        }
        if(trial>=1500){
            put(0x83);put(0xc1);put(7);
            put(0x39);put(0xc8);
            put(0x70+(trial%16));put(4);
            put(0x31);put(0xdb);
            put(0x01);put(0xc3);
            put(0xeb);put(2);
            check(plan.decode(pos+15) && plan.count==6,"conditional trace");
            return plan;
        }
        unsigned ops=4+trial%8;
        for(unsigned i=0;i<ops;++i){
            unsigned a=random()&3,b=random()&3;
            constexpr u8 kinds[]={0,1,4,5,6,7};
            unsigned op=kinds[random()%6];
            unsigned kind=random()%14,wide=random()&1,ext=random()&1;
            bool mem=kind>=7 && kind<=12;
            unsigned reg=kind==4 || kind==11?op:a;
            unsigned base=mem?6:b;
            auto modrm=[&](){
                put((mem?0x40:0xc0)|(reg<<3)|base);
                if(mem)put(8*(random()&15));
            };
            if(kind==13){put(0x90);continue;}
            if(kind==6){put(0x40|8);put(0x8d);put(0x44|(a<<3));put(0xd6);put(0x99);continue;}
            if(wide || ext)put(0x40|(wide<<3)|(ext<<2));
            switch(kind){
                case 0:case 1:case 7:case 8:put((op<<3)|(random()&3));modrm();break;
                case 2:case 9:put(0x88|(random()&3));modrm();break;
                case 3:put(0x84|(random()&1));modrm();break;
                case 4:case 11:{
                    unsigned mode=random()%3;
                    put(mode==2?0x81:mode==1?0x83:0x80);modrm();
                    immediate(mode==2?4:1);break;
                }
                case 5:case 10:
                    put(0x0f);put(0xb6|(random()&1)|((random()&1)<<3));modrm();break;
                case 12:{
                    bool big=random()&1;reg=0;
                    put(big?0xc7:0xc6);modrm();immediate(big?4:1);break;
                }
            }
        }
        put(0x70|(trial&15));put(0x9a);
        check(plan.decode(pos+15) && plan.count==ops+1,"unplanned slow opcode");
        return plan;
    }

    void verify(unsigned trial){
        auto plan=workload(trial);
        for(unsigned i=0;i<16;++i)reference.q[i]=native.q[i]=random();
        native.q[SI]=reference.q[SI]=data+(trial%8);
        native.fs=reference.fs=data+8;
        native.gs=reference.gs=data;
        native.q[SP]=reference.q[SP]=data+96;
        reference.ip=native.ip=guest;
        reference.flags=native.flags=(random()&mathFlags)|0x202;
        for(unsigned i=0;i<16;++i){
            reference.xmm[i].put<u64>(0,random());
            reference.xmm[i].put<u64>(1,random());
            native.xmm[i]=reference.xmm[i];
        }
        for(unsigned i=0;i<192;i+=8){
            u64 v=random();
            for(auto* m:{m1.get(),m2.get(),m3.get()})put64(m->ram.data()+data+i,v);
        }
        for(auto* m:{m1.get(),m2.get()})
            std::memcpy(m->ram.data()+guest,plan.source.data(),plan.length+8);
        auto initial=static_cast<Registers&>(native);
        unsigned expectedCount=plan.count,expectedOffset=plan.length;
        for(unsigned i=0;i<plan.count;++i){
            const auto& op=plan.nodes[i];
            reference.step();
            if(op.branchMask && reference.ip!=guest+op.at+op.insn.length){
                expectedCount=i+1;expectedOffset=unsigned(reference.ip-guest);break;
            }
        }
        auto armRet=arm(plan,initial);
        auto message=[&](const char* host){
            return std::string(host)+" translation mismatch at case "+std::to_string(trial);
        };
        check((armRet&127)==expectedCount && u8(armRet>>8)==expectedOffset &&
            (plan.condition!=18 || le64(m3->ram.data()+armFile+offsetof(Registers,ip))==reference.ip) &&
            !std::memcmp(m3->ram.data()+armFile,reference.q,sizeof(reference.q)) &&
            !std::memcmp(m3->ram.data()+armFile+offsetof(Registers,xmm),reference.xmm,sizeof(reference.xmm)) &&
            !std::memcmp(m3->ram.data()+data,m1->ram.data()+data,192) &&
            (((armRet>>16)^reference.flags)&mathFlags)==0,message("ARM64"));
        unsigned done=0;
        for(int i=0;i<480 && !done;++i)
            done=native.blocks->execute(native,Translator::limit);
        check(done==expectedCount && native.ip==reference.ip && native.flags==reference.flags &&
            !std::memcmp(native.q,reference.q,sizeof(reference.q)) &&
            !std::memcmp(native.xmm,reference.xmm,sizeof(reference.xmm)) &&
            !std::memcmp(m2->ram.data()+data,m1->ram.data()+data,192),message("Host"));
        if(plan.vectors){
            native.cr0|=8;
            native.ip=guest;
            check(!native.blocks->execute(native,Translator::limit),"CR0.TS must block vector translation");
            native.cr0&=~8ull;
        }
        if(trial%7==0){
            // Change the last byte, outside the lookup key. A stale block
            // must be rejected even when the first word remained identical.
            native.ip=guest;
            m2->ram[guest+plan.length-1]^=1;
            check(!native.blocks->execute(native,Translator::limit),"stale translated code");
        }
    }
    void tests(){
        m2->translateBlocks=true;
        native.enableTranslation();
        native.codeTag=guest&~4095;
        native.code=m2->ram.data()+native.codeTag;
        (void)native.ramPage(data,false);
        (void)native.ramPage(data,true);
        for(unsigned i=0;i<5000;++i)verify(i);
        Translator::Plan p;
        const u8 ops[]={0x83,0xc0,1,0x89,0x06,0x31,0xd2,0xeb,0};
        std::copy_n(ops,sizeof(ops),p.source.data());
        check(p.decode(40),"side exit decode");
        Registers initial{};
        initial.q[AX]=0xffffffff;initial.q[SI]=data;
        u32 result=arm(p,initial,2);
        check((result&65535)==0x301 && (result>>16&ZF),"ARM64 exit before failed store");
        std::memcpy(m2->ram.data()+guest,ops,sizeof(ops));
        initial.q[SI]=data+1;
        check((arm(p,initial)&127)==4,"ARM64 packed store");
        p.shared=true;
        check((arm(p,initial)&127)==1,"ARM64 shared unaligned exit");
        p.shared=false;
        initial.q[SI]=data+4093;
        check((arm(p,initial)&127)==1,"ARM64 page split exit");
        for(unsigned addr:{data+4093u,guest+8u,0xb0000000u}){
            native.q[SI]=addr;native.q[AX]=0xffffffff;
            native.ip=guest;
            // The alias of the executing code page is writable but may not
            // be modified by a block while its subsequent opcodes are live.
            if(addr==guest+8)(void)native.ramPage(addr,true);
            unsigned n=0;
            for(unsigned i=0;i<480 && !n;++i)n=native.blocks->execute(native,24);
            check(n==1 && native.ip==guest+3 && !native.q[AX] && (native.flags&ZF),
                "host exit preserves the last completed flags");
        }
        std::cout<<"5000 translated x86-64 blocks checked on host and simulated ARM64, exit guards OK\n";
    }

    static void run(){std::make_unique<TranslationTest>()->tests();}
};
} // namespace layer

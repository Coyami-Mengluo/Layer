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

    u32 arm(const Translator::Plan& p,const Registers& initial,unsigned unmap=0,bool lose=false,
            unsigned credit=0,unsigned requestAt=0){
        Translator::Buffer binary;
        // The modeled guest CPU is ARMv8.0. Exercise LDAXR/STLXR here
        // (including lost reservations), and the actual host path in verify.
        check(Translator::a64(p,binary,false),"AArch64 generation");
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
        sim.x[3]=credit;
        sim.x[4]=0; // standalone native call, no linked successor
        // Exercise the emitted bus poll deterministically. Connect a
        // self-edge in modeled RAM and post a request after N native BRs.
        constexpr u32 edge=armFile+1024,gate=edge+128,exit=edge+256;
        const u64 target=Arm64::base+armCode+Translator::Buffer::edgeOffset;
        if(requestAt){
            check(binary.edge && p.shared,"missing shared tail");
            sim.x[4]=Arm64::base+edge;
            put64(ram+edge+offsetof(NativeEdge,ip),initial.ip);
            put64(ram+edge+offsetof(NativeEdge,target),target);
            put64(ram+edge+offsetof(NativeEdge,charge),u64(p.count)-(1ull<<32));
            put64(ram+edge+offsetof(NativeEdge,next),sim.x[4]);
            put64(ram+edge+offsetof(NativeEdge,outcome),Arm64::base+exit);
            put64(ram+edge+offsetof(NativeEdge,gate),Arm64::base+gate);
            put32(ram+gate,3);
            put64(ram+exit,0);put64(ram+exit+8,0);
        }
        unsigned entries=0;
        sim.x[30]=0;
        sim.pc=Arm64::base+armCode;
        for(unsigned i=0;sim.pc && i<2400;++i){
            u64 offset=sim.pc-(Arm64::base+armCode);
            check(offset<binary.used && !(offset&3),"A64 branch out of range");
            if(requestAt && sim.pc==target && ++entries==requestAt+1)
                put32(ram+gate,busRequest+1);
            sim.last=le32(ram+armCode+offset);
            if(lose && (sim.last&0x3fe0fc00)==0x0800fc00)sim.exclusive=~0ULL;
            sim.here=sim.pc;
            sim.pc+=4;
            sim.step(sim.last);
        }
        check(!sim.pc,"A64 block did not return");
        if(requestAt){
            check(entries==requestAt+1 && le64(ram+exit)==Arm64::base+edge &&
                  le64(ram+exit+8)==(u64(requestAt)<<32)+credit-requestAt*p.count,
                  "native tail missed bus request or charged its successor");
        }
        return u32(sim.x[0]);
    }

    Translator::Plan workload(unsigned trial){
        Translator::Plan plan;
        auto* bytes=plan.source.data();
        unsigned pos=0;
        auto put=[&](unsigned v){bytes[pos++]=u8(v);};
        auto immediate=[&](unsigned n){for(unsigned j=0;j<n;++j)put(random());};
        if(trial>=38000){
            // Exercise all rotations of a contiguous 32-bit field, repeated
            // subfields, zero/all-ones, and masks with no ARM immediate.
            unsigned id=trial-38000,bits=2u<<((id/1024)%5);
            unsigned count=(id/32)%bits+1;
            u32 element=UINT32_MAX>>(32-count);
            for(unsigned shift=bits;shift<32;shift*=2)element|=element<<shift;
            u32 value=std::rotr(element,int(id&31));
            if(id>=5120)value=id%3?u32(random()):0;
            u64 literal=0;
            for(unsigned j=0;j<4;++j){
                unsigned mode=(id>>(2*j))&3;
                u64 word=mode==0?0:mode==1?65535:u16(random());
                literal|=word<<(16*j);
            }
            put(0x48);put(0xba);put64(bytes+pos,literal);pos+=8;
            constexpr u8 ops[]={1,4,6,0};
            auto k=ops[random()&3];
            if(random()&1)put(0x48);
            put(k?0x81:0xf7);put(0xc2|(k<<3));put32(bytes+pos,value);pos+=4;
            put(0xeb);put(0);
            check(plan.decode(pos+15) && plan.count==3,"constant materialization plan");
            return plan;
        }
        if(trial>=34000){
            // Ascending, descending, repeated and nonmonotonic addresses.
            // Each access must use the prior start, not the prior end.
            unsigned type=(trial/4)%4;
            bool store=trial&1;
            for(unsigned i=0;i<6;++i){
                unsigned reg=random()&15;
                if(reg==SI)reg=DI;
                if(type==3)put(0xf3);
                put(0x40|((reg>>3)<<2)|(type==2?8:0));
                if(type==3){put(0x0f);put(store?0x7f:0x6f);}
                else put((store?0x88:0x8a)|(type!=0));
                put(0x40|((reg&7)<<3)|SI);
                put((random()&7)*16);
            }
            put(0xeb);put(0);
            plan.shared=trial&2;
            check(plan.decode(pos+15) && plan.count==7 && plan.nodes[0].extent &&
                  plan.nodes[5].continuation,"coalesced access plan");
            return plan;
        }
        if(trial>=32120){
            auto dst=random()&15;
            unsigned src=trial&4?unsigned(SI):trial&8?unsigned(dst):unsigned(CX);
            put(0x83);put(0xc0);put(7);
            put(0x40|((trial&1)<<3)|((dst>>3)<<2)|(src>>3));put(0x0f);put(0xbc+((trial>>1)&1));
            put((trial&4?0x40:0xc0)|((dst&7)<<3)|(src&7));
            if(trial&4)put(32);
            put(0xeb);put(0);
            plan.shared=trial&32;
            check(plan.decode(pos+15) && plan.count==3,"bit scan plan");
            return plan;
        }
        if(trial>=27000){
            constexpr u8 fn[]={0,1,4,5,7};
            unsigned spec=(trial-27000)/256;
            unsigned dst=spec>=10?unsigned(CX):9;
            // The producer before the shift must remain live for CL=0.
            put(0x48);put(0x01);put(0xd3);
            put(0x40|((spec&1)<<3)|(dst>>3));put(0xd3);
            put(0xc0|(fn[(spec/2)%5]<<3)|(dst&7));
            put(0x0f);put(0x90+(trial&15));put(0xc0);
            put(0xeb);put(0);
            check(plan.decode(pos+15) && plan.count==4 && plan.nodes[0].flags==mathFlags,
                  "masked shift count must preserve flags");
            return plan;
        }
        if(trial>=26000){
            switch(trial%8){
                case 0:put(0x70+(trial/8)%16);put(0xfe);break;
                case 1:put(0x0f);put(0x80+(trial/8)%16);put32(bytes+pos,224);pos+=4;break;
                case 2:put(0xe9);immediate(4);break;
                case 3:put(0x41);put(0xff);put(0xe0+(trial/8)%8);break;
                case 4:put(0xe8);immediate(4);break;
                case 5:put(0xff);put(0xd0+(trial/8)%8);break;
                case 6:put(0xc3);break;
                default:put(0xff);put(0x25);put32(bytes+pos,data-guest-6);pos+=4;break;
            }
            check(plan.decode(pos+15) && plan.count==1 && plan.condition,"single transfer plan");
            return plan;
        }
        if(trial>=20000){
            // Mix partial-register writes with 32-bit zero extension, live
            // aliases and more distinct registers than fit in the A64 pool.
            auto reg=[&](){
                unsigned r=random()&(trial&1?15:3);
                return r==SI?unsigned(AX):r;
            };
            constexpr u8 ops[]={0x01,0x09,0x11,0x19,0x21,0x29,0x31,0x39,0x85,0x89};
            for(unsigned j=0;j<12;++j){
                unsigned a=reg(),b=reg(),kind=random()%16;
                if(kind==0){put(0x88);put(0xc4|(b&3)<<3|(a&3));continue;} // AH..BH
                if(kind==1){put(0x66);put(0x89);put(0xc0|(b&3)<<3|(a&3));continue;}
                if(kind>=12)b=0;
                put(0x40|((random()&1)<<3)|((b>>3)<<2)|(a>>3));
                if(kind==12 || kind==13){
                    put(0x81);put((kind==12?0xc0:0xe8)|(a&7));
                    put(random());put(random()&15);put(0);put(0);
                }else if(kind>=14){
                    put(0xff);put((kind==14?0xc0:0xc8)|(a&7));
                }else{
                    put(ops[kind-2]);put(0xc0|((b&7)<<3)|(a&7));
                }
            }
            put(0x70+(trial&15));put(4);
            put(0x48);put(0x83);put(0xc0);put(1);
            put(0x48);put(0x89);put(0x46);put(64);
            put(0xeb);put(0);
            plan.shared=random()&1;
            check(plan.decode(pos+15) && plan.count==16,"integer reuse plan");
            return plan;
        }
        if(trial>=18000){
            // Result flags feed only one condition before a clobber. Include
            // partial flag writers and branch exits that need every flag.
            unsigned cc=trial&15,form=(trial>>4)%4,producer=(trial>>6)%7;
            constexpr u8 ops[]={0x01,0x29,0x11,0x19,0x39,0xff,0xff};
            if(random()&1)put(0x48);
            put(ops[producer]);put(producer==5?0xc2:0xca);
            if(form==0){put(0x70+cc);put(3);}
            else if(form==1){put(0x41);put(0x0f);put(0x90+cc);put(0xc0);}
            else if(form==2){put(0x4d);put(0x0f);put(0x40+cc);put(0xc1);}
            else{put(0x11);put(0xd3);}
            put(0x83);put(0xc0);put(17);
            put(0xeb);put(0);
            check(plan.decode(pos+15) && plan.count==4,"live flags plan");
            if(form==3 && producer!=5 && producer!=6)
                check(plan.nodes[0].flags==CF,"ADC should request only CF");
            return plan;
        }
        if(trial>=16000){
            // Keep aliases in flight, then force both a memory guard and a
            // branch exit. Each exit must see exactly the completed values.
            auto vec=[&](u8 pre,u8 op,unsigned dst,unsigned src){
                if(pre)put(pre);
                put(0x40|((dst>>3)<<2)|(src>>3));
                put(0x0f);put(op);put(0xc0|((dst&7)<<3)|(src&7));
            };
            unsigned a=random()&15,b=random()&15,c=random()&15;
            vec(0xf3,0x6f,a,b);
            vec(0,0xc6,a,a);put((trial%4)*0x55);
            vec(0x66,0xfe,a,c);
            vec(0x66,0x70,b,a);put(random());
            vec(0xf3,0x10,c,b);
            put(0x74);put(11);
            vec(0x66,0xdf,b,a);
            put(0xf3);put(0x40|((b>>3)<<2));put(0x0f);put(0x7f);
            put(0x40|((b&7)<<3)|SI);put(64);
            vec(0x66,0x7e,c,AX);
            put(0xeb);put(0);
            plan.shared=random()&1;
            check(plan.decode(pos+15) && plan.count==10 && plan.vectors,"vector reuse plan");
            return plan;
        }
        if(trial>=14000){
            unsigned type=trial%3,source=random()&15;
            if(type || (random()&1))put(0xf0);
            put(0x40|(trial&1?8:0)|(source>>3)*4);
            if(type)put(0x0f);
            put(type==0?0x87:type==1?0xc1:0xb1);
            put(0x40|((source&7)<<3)|SI);put(16);
            put(0xeb);put(0);
            plan.shared=true;
            check(plan.decode(pos+15) && plan.count==2 && plan.nodes[0].atomic,"atomic plan");
            return plan;
        }
        if(trial>=4500){
            unsigned a=random()&15,b=random()&15,c=random()&15;
            auto sse=[&](u8 prefix,u8 opcode,unsigned dest,unsigned src,bool mem=false,int disp=0,bool wide=false){
                if(prefix)put(prefix);
                if(wide || dest>=8 || src>=8)put(0x40|(wide?8:0)|(dest>>3)*4|(src>>3));
                put(0x0f);put(opcode);
                put((mem?0x40:0xc0)|((dest&7)<<3)|(src&7));
                if(mem)put(disp);
            };
            if(trial>=10000){
                bool mem=random()&1,wide=random()&1;
                unsigned src=mem?unsigned(SI):b;
                if(trial<11000){
                    constexpr u8 ops[]={0x01,0x03,0x09,0x21,0x2b,0x33,0x39,0x3b,0x85,0x89,0x8b,
                                        0x81,0x83,0xc7,0xf7};
                    auto op=ops[trial%std::size(ops)];
                    put(0x66);
                    if(op==0xc7 || op==0xf7)a=0;
                    if(op==0x81 || op==0x83)a=(a&1)?0:5;
                    put(0x40|((a>>3)<<2)|(src>>3));
                    put(op);put((mem?0x40:0xc0)|((a&7)<<3)|(src&7));
                    if(mem)put(64);
                    if(op==0x81 || op==0xc7 || op==0xf7)immediate(2);
                    if(op==0x83)immediate(1);
                }else if(trial<12000){
                    if(trial%4==0){
                        if(wide)put(0x48);
                        put(0x98);
                    }else{
                        put(0x40|(wide?8:0)|((a>>3)<<2)|(src>>3));
                        if(trial%4==1){put(0x0f);put(0xaf);}
                        else put(trial%4==2?0x69:0x6b);
                        put((mem?0x40:0xc0)|((a&7)<<3)|(src&7));
                        if(mem)put(16);
                        if(trial%4>1)immediate(trial%4==2?4:1);
                    }
                }else if(trial<13000){
                    constexpr u8 ops[]={0x58,0x59,0x5c,0x5e};
                    sse(wide?0xf2:0xf3,ops[trial%4],a,src,mem,32);
                }else{
                    constexpr u8 ops[]={0x12,0x13,0x16,0x17};
                    u8 op=ops[trial%4];
                    mem|=bool(op&1);
                    sse(mem && wide?0x66:0,op,a,mem?unsigned(SI):b,mem,40);
                }
                put(0xeb);put(0);
                plan.shared=random()&1;
                check(plan.decode(pos+15) && plan.count==2,"word, multiply or scalar plan");
                return plan;
            }
            if(trial>=5000){
                bool mem=random()&1;
                unsigned src=mem?unsigned(SI):b;
                unsigned count=1;
                if(trial<6536){
                    unsigned form=(trial-5000)/256;
                    // Every immediate, both one- and two-input permutations.
                    bool shuffle=form%3!=0;
                    bool ram=form>=3 && form!=4;
                    sse(shuffle?0:0x66,shuffle?0xc6:0x70,a,ram?unsigned(SI):form%3==1?a:b,ram,16);
                    put(trial-5000);
                }else if(trial<7700){
                    constexpr u8 ops[]={0x58,0x59,0x5b,0x5c,0x5e,0x54,0x55,0x56,0x57};
                    auto op=ops[trial%std::size(ops)];
                    sse(op!=0x5b && (random()&1)?0x66:0,op,a,src,mem,32);
                }else if(trial<8600){
                    unsigned which=trial%8;
                    unsigned bits=which<3?16:which<6?32:64;
                    unsigned form=which==7?6:2*(which%3+1);
                    sse(0x66,bits==16?0x71:bits==32?0x72:0x73,form,a);
                    unsigned amounts[]={0,1,bits-1,bits,bits+1,255,unsigned(random())%bits};
                    put(amounts[(trial/8)%std::size(amounts)]);
                }else if(trial<7900){
                    sse(trial&2?0x66:0,0x14+(trial&1),a,src,mem,16);
                }else if(trial<9300){
                    constexpr u8 pref[]={0xf2,0xf2,0xf3,0xf3,0xf3,0x66,0x66,0x66};
                    constexpr u8 ops[]={0x10,0x11,0x10,0x11,0x7e,0xd6,0x6e,0x7e};
                    unsigned n=trial%std::size(ops);
                    sse(pref[n],ops[n],a,src,mem,64,n>=6 && (random()&1));
                }else{
                    constexpr u8 ops[]={0x60,0x61,0x62,0x64,0x65,0x66,0x68,0x69,0x6a,0x6c,0x6d,
                        0x74,0x75,0x76,0xd4,0xd5,0xda,0xdb,0xde,0xdf,0xea,0xeb,0xee,0xef,
                        0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe};
                    sse(0x66,ops[trial%std::size(ops)],a,src,mem,16);
                    sse(0x66,ops[random()%std::size(ops)],c,a);
                    sse(0xf3,0x7f,c,SI,true,96);
                    count=3;
                }
                put(0xeb);put(0);
                plan.shared=random()&1;
                check(plan.decode(pos+15) && plan.count==count+1 && plan.vectors,"packed SSE2 plan");
                return plan;
            }
            sse(0xf3,0x6f,a,SI,true,16);
            sse(0,0x10,c,SI,true,48);
            sse(0x66,0xef,a,b);
            sse(0x66,trial&1?0xda:0x74,a,c);
            sse(0x66,0x7f,a,b);
            sse(0x66,0xd7,(trial&1)?CX:10,b);
            sse(0xf3,0x7f,b,SI,true,96);
            put(0xeb);put(0);
            plan.shared=random()&1;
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
        std::atomic<u32> gate{1};
        native.gate=plan.shared?&gate:nullptr;
        for(unsigned i=0;i<16;++i)reference.q[i]=native.q[i]=random();
        bool atomic=trial>=14000 && trial<16000;
        native.q[SI]=reference.q[SI]=data+(plan.shared?0:trial%8);
        native.fs=reference.fs=data+8;
        native.gs=reference.gs=data;
        native.q[SP]=reference.q[SP]=data+96;
        if(trial>=32120 && trial<34000 && (trial&16)){
            auto b=plan.nodes[1].insn.b;
            if(!(trial&4))native.q[b]=reference.q[b]=trial&1?0:0xdeadbeef00000000ULL;
        }else if(trial>=27000 && trial<32120)
            native.q[CX]=reference.q[CX]=(reference.q[CX]&~255ull)|u8(trial-27000);
        reference.ip=native.ip=guest;
        reference.flags=native.flags=(random()&mathFlags)|0x202;
        for(unsigned i=0;i<16;++i){
            reference.xmm[i].put<u64>(0,random());
            reference.xmm[i].put<u64>(1,random());
            native.xmm[i]=reference.xmm[i];
        }
        for(unsigned i=0;i<192;i+=8){
            u64 v=random();
            if(i==16 && atomic && (trial&2))v=reference.q[AX];
            for(auto* m:{m1.get(),m2.get(),m3.get()})put64(m->ram.data()+data+i,v);
        }
        if(trial>=32120 && trial<34000 && (trial&20)==20)
            for(auto* m:{m1.get(),m2.get(),m3.get()})put64(m->ram.data()+reference.q[SI]+32,0);
        for(auto* m:{m1.get(),m2.get()})
            std::memcpy(m->ram.data()+guest,plan.source.data(),plan.length+8);
        auto initial=static_cast<Registers&>(native);
        if(atomic){
            auto failed=arm(plan,initial,0,true);
            check((failed&65535)==0 && !(((failed>>16)^initial.flags)&mathFlags) &&
                !std::memcmp(m3->ram.data()+armFile,initial.q,sizeof(initial.q)) &&
                !std::memcmp(m3->ram.data()+data,m1->ram.data()+data,192),"lost exclusive reservation");
        }
        unsigned expectedCount=plan.count,expectedOffset=plan.length;
        for(unsigned i=0;i<plan.count;++i){
            const auto& op=plan.nodes[i];
            if(trial>=16000 && op.memory && op.write && !op.continuation){
                auto failed=arm(plan,initial,2);
                check((failed&65535)==(op.at<<8|i) && !(((failed>>16)^reference.flags)&mathFlags) &&
                    !std::memcmp(m3->ram.data()+armFile,reference.q,sizeof(reference.q)) &&
                    !std::memcmp(m3->ram.data()+armFile+offsetof(Registers,xmm),reference.xmm,sizeof(reference.xmm)) &&
                    !std::memcmp(m3->ram.data()+data,m1->ram.data()+data,192),
                    "register spill at failed store "+std::to_string(trial));
            }
            reference.step();
            if(op.branchMask && reference.ip!=guest+op.at+op.insn.length){
                expectedCount=i+1;expectedOffset=unsigned(reference.ip-guest);break;
            }
        }
        auto armRet=arm(plan,initial);
        if(!(armRet&Translator::taken) && expectedCount==plan.count &&
           plan.condition && plan.condition<17)
            check(bool(armRet&Translator::a64Jump)==reference.test(plan.condition-1),
                  "A64 terminal Jcc on a full trace");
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
            // Keep the lookup key identical on long blocks. On short stubs
            // choose UD2: flipping one bit can select another valid cached
            // stub, which is allowed to execute immediately.
            native.ip=guest;
            if(plan.length>8)m2->ram[guest+plan.length-1]^=1;
            else put16(m2->ram.data()+guest,0x0b0f);
            check(!native.blocks->execute(native,Translator::limit),"stale translated code");
        }
        native.gate=nullptr;
    }
    void crossPage() {
        // Jump to an already executable second page and back. A data TLB
        // entry, a different CPL and a stale translation must not suffice.
        auto trial = std::make_unique<Machine>(4);
        trial->translateBlocks = true;
        LongCpu cpu{*trial,guest,0};
        cpu.enableTranslation();
        constexpr u32 remote = guest + 0x5000;
        for (u32 base : {guest, remote}) {
            u8* p = trial->ram.data() + base;
            p[0]=0x48; p[1]=0xff; p[2]=0xc0; // inc rax
            p[3]=0xe9;
            put32(p+4, (base == guest ? remote : guest) - base - 8);
            cpu.ip = base;
            (void)cpu.mem(base,1);
            check(!cpu.selectCodePage(),"data mapping used for execute");
            (void)cpu.translate(base,false,false,true);
            check(cpu.selectCodePage(),"executable RAM not found");
        }
        cpu.ip = guest;
        for(unsigned i=0;i<400;++i){
            cpu.entering=true;
            if(!cpu.accelerate(2))continue;
        }
        cpu.ip=guest;cpu.entering=true;cpu.q[AX]=0;
        auto n=cpu.accelerate(512);
        check(n>=480 && n<=512 && cpu.q[AX]*2==n,"cross-page chain budget");
        cpu.cs=3;
        check(!cpu.selectCodePage(),"kernel execute mapping reused by user");
        cpu.cs=16;
        cpu.reset();
        check(!cpu.selectCodePage(),"stale executable translation");
    }
    void ranges(){
        auto decode=[&](Bytes raw){
            Translator::Plan p;
            std::copy(raw.begin(),raw.end(),p.source.begin());
            check(p.decode(unsigned(raw.size()+15)) && p.count>=3,"range decode");
            return p;
        };
        auto split=[&](Bytes raw){
            auto p=decode(std::move(raw));
            check(!p.nodes[1].continuation,"unexpected guest address reuse");
        };
        split({0x48,0x8b,0x76,8,0x48,0x8b,0x4e,16,0xeb,0}); // first load changes RSI
        split({0x8a,0x20,0x8a,0x48,1,0xeb,0}); // AH aliases the low index bits of RAX
        split({0x8b,0x46,8,0x89,0x4e,16,0xeb,0}); // different permissions
        split({0x8b,0x46,8,0x8b,0x4e,17,0xeb,0}); // different alignment
        split({0x8b,0x46,8,0x64,0x8b,0x4e,16,0xeb,0}); // FS override
        split({0x8b,0x46,8,0x8b,0x4f,16,0xeb,0}); // different base
        split({0x8b,0x04,0x0e,0x8b,0x14,0x5e,0xeb,0}); // different index/scale
        split({0x8b,0x06,0x8b,0x8e,0,2,0,0,0xeb,0}); // large displacement
        auto p=decode({0x48,0x89,0x46,0,0x48,0x89,0x4e,0xf8,0x48,0x89,0x56,8,0xeb,0});
        check(p.nodes[0].before==8 && p.nodes[0].extent==24,"two-sided range");
        Registers initial{};
        initial.q[AX]=1;initial.q[CX]=2;initial.q[DX]=3;
        for(bool shared:{false,true}){
            p.shared=shared;
            for(unsigned pos:{0u,4088u}){
                initial.q[SI]=data+pos;
                auto* target=m3->ram.data()+data+pos;
                put64(target,0x42);
                check(!(arm(p,initial)&65535) && le64(target)==0x42,"split range changed memory");
            }
            for(unsigned pos:{8u,4080u}){
                initial.q[SI]=data+pos;
                auto* target=m3->ram.data()+data+pos;
                check((arm(p,initial)&127)==4 && le64(target-8)==2 && le64(target)==1 &&
                      le64(target+8)==3,"valid range at page end");
            }
        }
        auto machine=std::make_unique<Machine>(4);
        machine->translateBlocks=true;
        LongCpu cpu{*machine,guest,0};
        cpu.enableTranslation();
        cpu.codeTag=guest&~4095;
        cpu.code=machine->ram.data()+cpu.codeTag;
        std::copy_n(p.source.data(),p.length,machine->ram.data()+guest);
        (void)cpu.ramPage(data,true);
        cpu.q[AX]=1;cpu.q[CX]=2;cpu.q[DX]=3;
        auto run=[&](unsigned pos){
            cpu.ip=guest;
            cpu.q[SI]=data+pos;
            return cpu.blocks->execute(cpu,24);
        };
        for(unsigned i=0;i<400;++i)run(8);
        for(unsigned pos:{0u,4088u,8u,4080u}){
            auto* target=machine->ram.data()+data+pos;
            put64(target,0x42);
            if(pos==0 || pos==4088)
                check(!run(pos) && le64(target)==0x42,"split host range changed memory");
            else check(run(pos)==4 && le64(target-8)==2 && le64(target)==1 &&
                       le64(target+8)==3,"valid host range at page end");
        }
    }
    void armConditions(){
        u32 old=sim.ps;
        for(unsigned f=0;f<16;++f){
            sim.ps=(f<<28)|0x3c5;
            const bool n=f&8,z=f&4,c=f&2,v=f&1;
            const bool values[]={z,!z,c,!c,n,!n,v,!v,c&&!z,!c||z,n==v,n!=v,
                                !z&&n==v,z||n!=v,true,true};
            for(unsigned cc=0;cc<16;++cc)
                check(sim.cond(cc)==values[cc],"A64 NZCV predicate");
        }
        sim.ps=old;
    }
    void terminalConditions(){
        // Include carry-in, borrow polarity, overflow and INC/DEC (which
        // preserve CF). Check the native predicate against the x86 ALU,
        // including short operand widths with left-aligned host NZCV.
        for(unsigned width:{1u,2u,4u,8u}){
            const u64 top=1ULL<<(width*8-1);
            const u64 values[]={0,1,top-1,top,top+1,top*2-1};
            for(unsigned fn=0;fn<10;++fn){
                if(width<4 && (fn==2 || fn==3))continue;
                if(width<4 && fn>=8)continue; // FE and 66 FF use the interpreter
                for(unsigned cc=0;cc<16;++cc){
                    Translator::Plan plan;
                    unsigned n=0;
                    if(width==8)plan.source[n++]=0x48;
                    if(width==2)plan.source[n++]=0x66;
                    plan.source[n++]=u8(fn<8 ? (fn<<3)|(width!=1) : 0xff);
                    plan.source[n++]=u8(fn<8 ? 0xd8 : fn==8 ? 0xc0 : 0xc8);
                    plan.source[n++]=u8(0x70+cc);
                    plan.source[n++]=0x80;
                    check(plan.decode(32) && plan.count==2 && plan.condition==cc+1,
                          "A64 terminal ALU plan width="+std::to_string(width)+" fn="+std::to_string(fn));
                    for(unsigned j=0;j<6;++j){
                        Registers init{};
                        init.q[AX]=values[j];
                        init.q[BX]=values[(j+2)%6];
                        init.flags=0x8202|(j&1);
                        reference.flags=init.flags;
                        reference.alu(fn<8 ? fn : fn==8 ? 0 : 5,init.q[AX],fn<8 ? init.q[BX] : 1,width);
                        if(fn>=8)reference.flags=(reference.flags&~u64(CF))|(init.flags&CF);
                        auto r=arm(plan,init);
                        check(bool(r&Translator::a64Jump)==reference.test(cc) &&
                              !(((r>>16)^reference.flags)&mathFlags),
                              "A64 terminal ALU flags or predicate width="+std::to_string(width)+
                              " fn="+std::to_string(fn)+" cc="+std::to_string(cc)+
                              " case="+std::to_string(j));
                    }
                }
            }
        }
    }
    void nativeLoops(){
        // Validate every Jcc independently with the checker's A64 engine.
        // MOV leaves every arithmetic flag alone. A zero-credit entry must
        // always run once, every other budget is in guest instructions.
        for(unsigned cc=0;cc<16;++cc){
            Translator::Plan p;
            const u8 bytes[]={0x89,0xd8,u8(0x70+cc),0xfc};
            std::copy_n(bytes,sizeof(bytes),p.source.data());
            check(p.decode(32) && p.count==2,"A64 Jcc self-loop plan");
            for(unsigned mask=0;mask<64;++mask){
                Registers initial{};
                initial.flags=(mask&1?CF:0)|(mask&2?ZF:0)|(mask&4?SF:0)|
                              (mask&8?OF:0)|(mask&16?PF:0)|(mask&32?AF:0)|2;
                if(mask&32)initial.flags|=1u<<15; // reserved, not a branch hint
                reference.flags=initial.flags;
                auto r=arm(p,initial,0,false,7);
                check(bool(r&Translator::a64Jump)==reference.test(cc),
                      "A64 terminal condition marker");
                check((r&127)==2 && ((r>>16)&mathFlags)==(initial.flags&mathFlags) &&
                      (sim.x[0]>>32)==(reference.test(cc)?3u:0u),"native Jcc budget or flags");
            }
        }
        Translator::Plan p;
        const u8 seq[]={0x48,0x89,0x06,0x48,0x83,0xc6,8,0x48,0xff,0xc9,0x75,0xf4};
        std::copy_n(seq,sizeof(seq),p.source.data());
        check(p.decode(48) && p.count==4,"A64 memory loop plan");
        Registers state{};
        state.q[SI]=data+4096-24;state.q[CX]=7;state.q[AX]=0x1234;
        state.flags=CF|OF|ZF|SF;
        auto r=arm(p,state,0,false,24);
        auto* file=m3->ram.data()+armFile;
        check((sim.x[0]>>32)==3 && (r&127)==0 && !(r>>16&(ZF|SF|OF)) &&
              le64(file+SI*8)==data+4096 && le64(file+CX*8)==4,
              "A64 loop guard after three completed iterations");
        p.shared=true;
        check((arm(p,state,0,false,24)&127)==4 && (sim.x[0]>>32)==0,
              "concurrent loop skipped source or bus check");
    }
    void loop(){
        auto machine=std::make_unique<Machine>(4);
        machine->translateBlocks=true;
        LongCpu c{*machine,guest,0};
        c.enableTranslation();
        c.codeTag=guest&~4095;
        c.code=machine->ram.data()+c.codeTag;
        // mov [rsi],rax / add rsi,8 / dec rcx / jnz back
        const u8 program[]={0x48,0x89,0x06,0x48,0x83,0xc6,8,0x48,0xff,0xc9,0x75,0xf4};
        std::copy_n(program,sizeof(program),machine->ram.data()+guest);
        (void)c.ramPage(data,true);
        c.q[AX]=0x12345678;
        auto run=[&](u64 ptr,u64 n,unsigned budget){
            c.ip=guest;c.q[SI]=ptr;c.q[CX]=n;
            return c.blocks->execute(c,budget);
        };
        for(unsigned i=0;i<400;++i)run(data,1,24);
        check(run(data,17,96)==68 && c.ip==guest+sizeof(program) && !c.q[CX] &&
              le64(machine->ram.data()+data+128)==c.q[AX],"loop exit count");
        auto n=run(data,800,99);
        check(n>=76 && n<=99 && c.ip==guest && c.q[CX]==800-n/4,"loop budget");
        check(run(data+4096-24,7,128)==12 && c.ip==guest && c.q[SI]==data+4096 &&
              !c.entering && c.q[CX]==4,"guard on repeated entry");
        std::atomic<u32> gate{1};
        c.gate=&gate;
        for(unsigned i=0;i<160;++i)run(data,1,24);
        check(run(data,17,128)==68 && c.ip==guest+sizeof(program),"ordered self-edge count");
        gate.store(busRequest+1);
        check(run(data,17,128)==4 && c.ip==guest,"ordered self-edge missed bus request");
        gate.store(1);
        machine->ram[guest+11]=0;
        check(!run(data,17,128),"stale ordered self-edge displacement");
        machine->ram[guest+11]=0xf4;
        c.gate=nullptr;
        machine->ram[guest+11]=0;
        check(!run(data,17,128),"stale loop displacement");
    }
    void memoryModes(){
        std::atomic<u32> gate{1};
        auto run=[&](u64 address,bool concurrent){
            native.gate=concurrent?&gate:nullptr;
            native.ip=guest;
            native.q[SI]=address;
            native.q[AX]=0x5afe0123456789abULL;
            native.xmm[0]={};
            auto n=native.blocks->execute(native,24);
            native.gate=nullptr;
            return n;
        };
        for(unsigned k=0;k<4096;++k)
            m2->ram[data+k]=m3->ram[data+k]=u8(k*31+(k>>8));
        for(auto bytes:{Bytes{0x66,0x8b,0x06},Bytes{0x8b,0x06},Bytes{0x48,0x8b,0x06},
                        Bytes{0xf3,0x0f,0x6f,0x06},Bytes{0x0f,0x10,0x06}}){
            bytes.insert(bytes.end(),{0xeb,0});
            Translator::Plan p;
            p.shared=true;
            std::copy(bytes.begin(),bytes.end(),p.source.begin());
            check(p.decode(32) && p.count==2,"packed read decode");
            auto n=p.nodes[0].insn.width;
            std::memcpy(m2->ram.data()+guest,p.source.data(),16);
            for(unsigned i=0;i<160;++i)run(data,true);
            for(unsigned k=0;k<64;++k){
                unsigned pos=k<32?k:4096-64+k;
                Registers initial{};
                initial.q[AX]=0x5afe0123456789abULL;
                initial.q[SI]=data+pos;
                auto count=arm(p,initial)&127;
                auto host=run(data+pos,true);
                if(pos+n>4096){
                    check(!count && !host,"split read was not guarded");
                    continue;
                }
                auto* source=m2->ram.data()+data+pos;
                auto* file=m3->ram.data()+armFile;
                auto valid=[&](u64 reg,const u8* vec){
                    if(n==16)return !std::memcmp(vec,source,16);
                    u64 scalar=n==2?initial.q[AX]:0;
                    std::memcpy(&scalar,source,n);
                    return reg==scalar;
                };
                check(count==2 && valid(le64(file),file+offsetof(Registers,xmm)),"A64 acquire split");
#if defined(__aarch64__)
                check(host==2,"A64 native packed read fell back");
#else
                check(host==2 || pos%std::min(8u,unsigned(n)),"aligned load fell back");
#endif
                if(host)check(valid(native.q[AX],native.xmm[0].b.data()),"native packed read");
            }
        }
        // Never re-use an exclusive STR in a concurrent slice. Conversely,
        // a parallel guard must not disable the hot exclusive path on wake.
        const u8 store[]={0x89,0x06,0xeb,0};
        std::memcpy(m2->ram.data()+guest,store,sizeof(store));
        for(unsigned i=0;i<160;++i)run(data,false);
        check(run(data+1,false)==2,"exclusive packed store");
        for(unsigned i=0;i<160;++i)run(data,true);
        check(run(data,true)==2,"concurrent aligned store");
        put64(m2->ram.data()+data,0);
        check(!run(data+1,true) && !le64(m2->ram.data()+data),"concurrent store used private code");
        check(run(data+1,false)==2,"exclusive code lost after mode switch");
        // A packed range must not bypass a stricter alignment guard.
        Translator::Plan pair;
        const u8 vec[]={0x0f,0x10,0x06,0x0f,0x28,0x4e,16,0xeb,0};
        std::copy_n(vec,sizeof(vec),pair.source.data());
        check(pair.decode(32) && !pair.nodes[1].continuation,"mixed SIMD alignment grouped");
        Registers initial{};
        initial.q[SI]=data+8;
        for(bool shared:{false,true}){
            pair.shared=shared;
            check((arm(pair,initial)&127)==1,"aligned move requires #GP side exit");
        }
        // A page fault in the upper eight bytes must not leak the low half.
        auto* ram=m2->ram.data();
        const u64 pde=le64(ram+0x3008);
        put64(ram+0x3008,0);
        native.reset();
        put64(ram+0x1ffff8,0x12345678);
        try{
            native.vwrite({-1,0x1ffff8},Xmm{});
            check(false,"missing second-page vector fault");
        }catch(const Fault& f){
            check(f.number==14 && f.code==2 && native.cr2==0x200000 &&
                  le64(ram+0x1ffff8)==0x12345678,"partial vector write on fault");
        }
        put64(ram+0x3008,pde);
        native.reset();
    }
    void sourceValidation(bool shared){
        auto vm=std::make_unique<Machine>(4);
        vm->translateBlocks=true;
        LongCpu c{*vm,guest,0};
        c.enableTranslation();
        c.codeTag=guest&~4095;
        c.code=vm->ram.data()+c.codeTag;
        std::atomic<u32> gate{1};
        c.gate=shared?&gate:nullptr;
        for(unsigned offset=0;offset<8;++offset){
            u32 start=guest+offset;
            auto* p=vm->ram.data()+start;
            for(unsigned length=9;length<=80;length+=length<40?1:8){
                // Span several whole and partial chunks at every alignment.
                // Repeated five-byte MOVs keep the plan below the node limit.
                unsigned moves=(length-2)/5;
                std::fill(p,p+length+8,0x90);
                for(unsigned i=0;i<moves;++i){
                    p[5*i]=0xb8;put32(p+5*i+1,length*8+offset);
                }
                p[length-2]=0xeb;p[length-1]=0;
                auto run=[&](){c.ip=start;return c.blocks->execute(c,24);};
                for(unsigned k=8;k<length;++k){
                    for(unsigned i=0;i<160 && !run();++i){}
                    p[length]^=0xff;
                    check(run()==length-4*moves-1 && c.ip==start+length,"validated past the source span");
                    p[k]^=1;
                    check(!run() && c.ip==start,"missed changed source byte");
                    p[k]^=1;
                }
            }
        }
        c.gate=nullptr;
    }
    void forwardJumps(){
        // Invalid instructions in the skipped regions must not execute.
        const u8 bytes[]={0xff,0xc0,0xeb,4,0x0f,0x0b,0xcc,0xcc,0x83,0xc0,2,
                          0xeb,3,0x0f,0x0b,0xcc,0xff,0xc9,0x75,0xec};
        Translator::Plan p;
        std::copy_n(bytes,sizeof(bytes),p.source.data());
        check(p.decode(48) && p.count==6 && p.length==20 && p.jump==-20 &&
              p.nodes[2].at==8 && p.nodes[4].at==16,"A64 short trace layout");
        Registers init{};
        init.q[AX]=2;init.q[CX]=4;
        auto result=arm(p,init,0,false,18);
        auto* file=m3->ram.data()+armFile;
        check((result&65535)==(20u<<8|6) && (sim.x[0]>>32)==3 &&
              le64(file+AX*8)==14 && !le64(file+CX*8),"A64 jump trace retirement");
        for(bool shared:{false,true}){
            Translator::Plan limit;
            limit.shared=shared;
            std::copy_n(bytes,sizeof(bytes),limit.source.data());
            check(limit.decode(shared?48:21) && limit.count==2 && limit.length==4 &&
                  limit.condition==17 && limit.jump==4,"jump trace crossed page or SMP boundary");
        }
        Translator::Plan g;
        const u8 store[]={0xb8,7,0,0,0,0xeb,2,0x0f,0x0b,0x89,0x06,0xeb,0};
        std::copy_n(store,sizeof(store),g.source.data());
        init.q[SI]=data;
        check(g.decode(36) && (arm(g,init,2)&65535)==0x902 && le64(file+AX*8)==7,
              "guard lost jump displacement or register prefix");
    }
    void arenaPages(){
        // Metadata and bytes only: no synthetic test bytes are executed.
        CodeArena arena;
        std::array<u8,16384> sample{};
        auto first=arena.publish(sample.data(),80);
        check(first!=UINT64_MAX && !arena.ready(first) && arena.seal() && arena.ready(first),
              "JIT first seal");
        u64 last=first;
        const unsigned lengths[]={71,3973,4097,15377,16384,4096,121,8112};
        for(unsigned i=0;i<4096 && !arena.expired(first);++i){
            auto n=lengths[i%std::size(lengths)];
            sample[0]=u8(i);sample[n-1]=u8(~i);
            auto at=arena.publish(sample.data(),n);
            check(at!=UINT64_MAX && at>last && (at&16383)+n<=16384 &&
                  !arena.ready(at) && arena.seal() && arena.ready(at) && arena.ready(at+n-1) &&
                  !std::memcmp(arena.entry(at),sample.data(),n),"JIT seal or re-entry");
            last=at;
        }
        check(arena.expired(first) && !arena.ready(first) && arena.ready(last),
              "JIT unit did not retire on wrap");
    }
    void shortNearTrace(){
        auto machine=std::make_unique<Machine>(4);
        machine->translateBlocks=true;
        LongCpu cpu{*machine,guest,0};
        cpu.enableTranslation();
        (void)cpu.translate(guest,false,false,true);
        check(cpu.selectCodePage(),"chain execute mapping");
        auto* ram=machine->ram.data();
        // Two hot entries with a displacement beyond the eight-byte key.
        // e9 +4 ; ... ; inc rax / nops / e9 back
        const u8 ops[]={0x48,0xff,0xc0,0xe9,4,0,0,0,0x90,0x90,0x90,0x90,
                        0x48,0xff,0xc0,0x90,0x90,0xe9,0xea,0xff,0xff,0xff};
        std::memcpy(ram+guest,ops,sizeof(ops));
        for(unsigned i=0;i<320;++i){
            cpu.ip=guest+(i%2)*12;
            cpu.blocks->execute(cpu,24);
        }
        cpu.ip=guest;cpu.entering=true;cpu.q[AX]=0;
        unsigned n=cpu.accelerate(1025);
        check(n>=1001 && n<=1025 && cpu.translationStats().linked==0 &&
              cpu.q[AX]==2*(n/6)+(n%6!=0),"near trace retirement");
        ram[guest+21]=0;
        cpu.ip=guest;cpu.entering=true;
        check(cpu.accelerate(512)==0 && cpu.ip==guest,"near trace persisted across source edit");
        ram[guest+21]=0xff;
        std::atomic<u32> gate{1};
        cpu.gate=&gate;
        for(unsigned i=0;i<320;++i){
            cpu.ip=guest+(i%2)*12;
            cpu.blocks->execute(cpu,24);
        }
        auto linked=cpu.translationStats().linked;
        cpu.ip=guest;cpu.entering=true;
        check(cpu.accelerate(512)>=488 && cpu.translationStats().linked==linked,
              "parallel execution reused exclusive links");
        gate.store(busRequest+1);
        cpu.ip=guest;cpu.entering=true;
        check(cpu.accelerate(512)==2 && cpu.ip==guest+12,"bus request ignored");
        cpu.gate=nullptr;
    }
    void pageChain(){
        auto machine=std::make_unique<Machine>(4);
        machine->translateBlocks=true;
        LongCpu cpu{*machine,guest,0};
        cpu.enableTranslation();
        (void)cpu.translate(guest,false,false,true);
        check(cpu.selectCodePage(),"chain execute mapping");
        auto* ram=machine->ram.data();
        // Skip more than the maximum trace gap to force a pair of
        // linked entries. The last byte lies outside the lookup key.
        const u8 first[]={0x48,0xff,0xc0,0xe9,40,0,0,0};
        const u8 second[]={0x48,0xff,0xc0,0x90,0x90,0xe9,0xc6,0xff,0xff,0xff};
        std::memcpy(ram+guest,first,sizeof(first));
        std::memcpy(ram+guest+48,second,sizeof(second));
        for(unsigned i=0;i<320;++i){
            cpu.ip=guest+(i%2)*48;
            cpu.blocks->execute(cpu,24);
        }
        cpu.ip=guest;cpu.entering=true;cpu.q[AX]=0;
        unsigned n=cpu.accelerate(1025);
        check(n>=1001 && n<=1025 && cpu.translationStats().linked>250 &&
              cpu.q[AX]==2*(n/6)+(n%6!=0),"exclusive linked count");
#if defined(__aarch64__)
        check(cpu.translationStats().nativeLinks>250,"no native inter-block branches");
#endif
        for(unsigned limit=24;limit<155;++limit){
            cpu.ip=guest;cpu.entering=true;cpu.q[AX]=0;
            auto old=cpu.translationStats();
            auto used=cpu.accelerate(limit);
            auto now=cpu.translationStats();
            check(used<=limit && used+24>limit && now.instructions-old.instructions==used &&
                  (used%6==0 || used%6==2) && cpu.ip==guest+(used%6?48:0) &&
                  cpu.q[AX]==2*(used/6)+(used%6!=0),"native chain retirement");
        }
        ram[guest+57]=0;
        cpu.ip=guest;cpu.entering=true;
        check(cpu.accelerate(512)==2 && cpu.ip==guest+48,"chain persisted across source edit");
        ram[guest+57]=0xff;
        std::atomic<u32> gate{1};
        cpu.gate=&gate;
        for(unsigned i=0;i<320;++i){
            cpu.ip=guest+(i%2)*48;
            cpu.blocks->execute(cpu,24);
        }
        auto linked=cpu.translationStats().linked;
        cpu.ip=guest;cpu.entering=true;
        check(cpu.accelerate(512)>=488 && cpu.translationStats().linked==linked,
              "parallel execution reused exclusive links");
        gate.store(busRequest+1);
        cpu.ip=guest;cpu.entering=true;
        check(cpu.accelerate(512)==2 && cpu.ip==guest+48,"bus request ignored");
        cpu.gate=nullptr;
    }
    void indirectTurns(){
        for(u8 last:{0xfa,0xfb}){
            Translator::Plan p;
            p.source={0xf3,0x0f,0x1e,last,0x0f,0x0b};
            check(p.decode(24) && p.count==1 && p.length==4 &&
                  p.nodes[0].insn.kind==Translator::Op::Nop,"standalone ENDBR");
        }
#if defined(__aarch64__)
        auto m=std::make_unique<Machine>(4);
        m->translateBlocks=m->desktopTurns=m->turnCacheActive=true;
        m->longCpu=std::make_unique<LongCpu>(*m,guest,0);
        CpuCluster cluster(*m,2);
        auto& c=*cluster.cores[0];
        auto* ram=m->ram.data();
        constexpr u32 ret=guest,jump=guest+48,target=guest+4096,stop=guest+0x7000;
        ram[ret]=0xc3;
        ram[jump]=0xff;ram[jump+1]=0xe3; // jmp rbx
        const u8 body[]={0x48,0xff,0xc1,0xff,0xe2}; // inc rcx; jmp rdx
        std::memcpy(ram+target,body,sizeof(body));
        put64(ram+data,target);
        c.enableTranslation();
        for(u32 addr:{ret,jump,target}){
            c.ip=addr;(void)c.translate(addr,false,false,true);
            check(c.selectCodePage(),"indirect execute mapping");
            c.q[BX]=target;c.q[DX]=stop;
            (void)c.ramPage(data,false);
            for(unsigned i=0;i<156;++i){
                c.ip=addr;c.q[SP]=data;c.blocks->execute(c,24);
            }
            c.pendingCode[c.pendingCount++]=addr>>12;
        }
        cluster.publishCodePages();++m->codeWindow;
        (void)c.ramPage(data,false);
        auto run=[&](u32 pc,unsigned left){
            c.ip=pc;c.entering=true;c.q[SP]=data;c.q[CX]=0;
            return c.accelerate(left);
        };
        check(run(target,2)==2 && c.ip==stop,"publish indexed destination");
        // With credit below the dispatcher loop minimum, only generated
        // code can run the second block. Neither source has a prior edge.
        for(u32 pc:{ret,jump}){
            auto n=c.translationStats().nativeLinks;
            check(run(pc,3)==3 && c.ip==stop && c.q[CX]==1 &&
                  c.q[SP]==data+(pc==ret?8:0) && c.translationStats().nativeLinks==n+1,
                  "indirect native probe");
            check(run(pc,2)==1 && c.ip==target && !c.q[CX],"indexed credit");
        }
        c.q[BX]=target^8193;
        check(NativeEdge::bucket(c.q[BX])==NativeEdge::bucket(target) && run(jump,3)==1 &&
              c.ip==c.q[BX] && !c.q[CX],"indexed collision");
        c.q[BX]=target;
        ++m->codeWindow;
        check(run(ret,3)==1 && c.ip==target && !c.q[CX],"stale indexed domain");
#endif
    }
    void protectedTurns(){
        auto m=std::make_unique<Machine>(4);
        m->translateBlocks=m->desktopTurns=true;
        m->cooperative=m->graphics3D=true;
        m->longCpu=std::make_unique<LongCpu>(*m,guest,0);
        CpuCluster cluster(*m,2);
        auto& a=*cluster.cores[0];
        auto& b=*cluster.cores[1];
        auto* ram=m->ram.data();
        constexpr u32 dest=guest+4096,alias=dest+0x200000;
        constexpr u32 pte=0x9000+8*(guest>>12);
        const u8 first[]={0x48,0xff,0xc0,0xe9,0xf8,0x0f,0,0};
        const u8 second[]={0x48,0xff,0xc0,0x90,0x90,0xe9,0xf6,0xef,0xff,0xff};
        std::memcpy(ram+guest,first,sizeof(first));
        std::memcpy(ram+dest,second,sizeof(second));
        put64(ram+0x3000,0x9003);put64(ram+0x3008,0x83);
        put64(ram+pte,(guest&~4095u)|3);
        put64(ram+pte+8,(dest&~4095u)|3);
        a.efer|=0x800;
        a.enableTranslation();
        check(a.blocks && !a.unavailable,"turn cache allocation");
        check(b.ramPage(alias,true)==ram+dest,"turns alias");
        for(unsigned i=0;i<400;++i){
            a.ip=(i&1)?dest:guest;
            (void)a.translate(a.ip,false,false,true);
            check(a.selectCodePage(),"turn execute mapping");
            a.blocks->execute(a,24);
        }
        m->turnCacheActive=true;++m->codeWindow;
        auto run=[&](unsigned budget=1026){
            a.ip=guest;a.entering=true;a.q[AX]=0;
            return a.accelerate(budget);
        };
        check(run()>=1002 && a.pendingCount>=2,"missing turn hints");
        cluster.publishCodePages();
        auto old=a.translationStats();
        auto used=run();
        check(used>=1002 && used<=1026 && a.q[AX]==2*(used/6)+(used%6!=0),
              "turn charge or register mismatch");
#if defined(__aarch64__)
        check(a.translationStats().nativeLinks-old.nativeLinks>=330,"no cross-page BR");
#ifdef LAYER_PROFILE
        check(a.translationStats().crossRuns && a.translationStats().turnHits,
              "no cross-page endpoints or reuses");
#endif
#else
        (void)old;
#endif
        check(run(2)==2 && a.ip==dest && a.q[AX]==1,"turns over budget");
        // An execute permission check must survive an unchanged physical
        // mapping and byte-for-byte identical source.
        put64(ram+pte+8,le64(ram+pte+8)|(1ULL<<63));
        a.reset();(void)a.translate(guest,false,false,true);
        check(run()==2 && a.ip==dest,"NX target bypassed");
        bool nx=false;
        try{a.cached();}catch(Fault f){nx=f.number==14 && (f.code&17)==17;}
        check(nx,"execute miss did not deliver NX");
        put64(ram+pte+8,le64(ram+pte+8)&~(1ULL<<63));
        a.reset();(void)a.translate(guest,false,false,true);
        (void)a.translate(dest,false,false,true);
        check(run()>=1002,"rebind after CR3");
        // Evict the execute slot with a colliding, still-mapped data page.
        for(u32 i=0;i<4096;++i){
            const u64 tag=u64(i)<<3;
            if(&a.pageSlot(tag)!=&a.pageSlot((u64(dest>>12)<<3)|1))continue;
            if(i>=512)put64(ram+0x3000+(i>>9)*8,0x83);
            else put64(ram+0x9000+i*8,3);
            (void)a.translate(u64(i)<<12,false);
            break;
        }
        check(run()==2 && a.ip==dest,"evicted execute slot reused");
        (void)a.translate(dest,false,false,true);
        check(run()>=1002,"rebind after eviction");
        b.store(alias+9,1,0);
        check(!(cluster.codePages[dest>>12]&1) && run()==2 && a.ip==dest,
              "turn alias suffix write");
        b.store(alias+9,1,0xff);
        a.pendingCode[0]=dest>>12;a.pendingCount=1;cluster.publishCodePages();
        for(unsigned i=0;i<350;++i)run();
        check(run()>=1002,"reprotect");
        // Simulate a device DMA while both workers are parked.
        m->linuxBoot=true;
        m->output(0x80,0,1);
        ram[dest+9]=0;
        check(run()==2 && a.ip==dest,"device edited protected suffix");
        m->turnCacheActive=false;
    }
    void desktopOps(){
        auto m=std::make_unique<Machine>(4);
        LongCpu c{*m,guest,0};
        auto* p=m->ram.data()+guest;
        (void)c.translate(guest,false,false,true);
        check(c.selectCodePage(),"desktop op page");
        const u8 code[]={0x66,0x66,0x2e,0x0f,0x1f,0x84,0,0,0,0,0,0x99,0xf7,0xf9};
        std::memcpy(p,code,sizeof(code));
        c.q[AX]=u32(-103);c.q[CX]=7;
        check(c.cached() && c.ip==guest+11 && c.cached() && c.q[DX]==0xffffffff &&
              c.cached() && c.q[AX]==u32(-14) && c.q[DX]==u32(-5),"padding or CDQ / IDIV");
        for(int i:{0,1,2}){
            c.ip=guest+12;c.q[DX]=i==2?0x80000000:0xffffffff;
            c.q[AX]=i==2?0:0x80000000;c.q[CX]=i?0xffffffff:0;
            auto lo=c.q[AX],hi=c.q[DX];
            bool fault=false;
            try{c.cached();}catch(Fault f){fault=f.number==0;}
            check(fault && c.q[AX]==lo && c.q[DX]==hi,"imprecise cached IDIV");
        }
    }
    void concurrentChain(){
        Translator::Plan loop;
        loop.shared=true;
        loop.source={0x48,0xff,0xc0,0xeb,0xfb}; // inc rax / jmp -5
        Registers state{};
        state.ip=guest;
        check(loop.decode(32) && loop.count==2 && (arm(loop,state,0,false,100,3)&127)==2 &&
              le64(m3->ram.data()+armFile+AX*8)==4,"in-flight A64 bus poll");
        check(CpuCluster::interactiveAdvance(0,500000,5000,4)==0 &&
              CpuCluster::interactiveAdvance(100,500000,5000,0)==100 &&
              CpuCluster::interactiveAdvance(100,500000,5000,4)==400 &&
              CpuCluster::interactiveAdvance(100,500000,5000,8)==800 &&
              CpuCluster::interactiveAdvance(100,500000,155,8)==155 &&
              CpuCluster::interactiveAdvance(10000,500000000,50000,4)==29090 &&
              CpuCluster::interactiveAdvance(200,50,50,4)==200,"desktop clock bounds");
        auto m=std::make_unique<Machine>(4);
        m->translateBlocks=true;
        m->longCpu=std::make_unique<LongCpu>(*m,guest,0);
        CpuCluster cluster(*m,2);
        auto& a=*cluster.cores[0];
        auto& b=*cluster.cores[1];
        auto* ram=m->ram.data();
        const u8 first[]={0x48,0xff,0xc0,0xe9,40,0,0,0};
        const u8 second[]={0x48,0xff,0xc0,0x90,0x90,0xe9,0xc6,0xff,0xff,0xff};
        std::memcpy(ram+guest,first,sizeof(first));
        std::memcpy(ram+guest+48,second,sizeof(second));
        // A second writable 2 MiB mapping of the same guest frame.
        constexpr u32 alias=guest+0x200000;
        put64(ram+0x3008,0x83);
        check(b.ramPage(alias,true)==ram+guest,"physical write alias");
        unsigned stamp=b.stamp;
        a.enableTranslation();
        (void)a.translate(guest,false,false,true);
        check(a.selectCodePage(),"concurrent execute mapping");
        cluster.gate=1;
        a.gate=&cluster.gate;
        for(unsigned i=0;i<350;++i){
            a.ip=guest+(i%2)*48;
            a.blocks->execute(a,24);
        }
        auto run=[&](){
            a.ip=guest;a.entering=true;a.q[AX]=0;
            return a.accelerate(1025);
        };
        check(run()>=1001 && a.pendingCount && !a.translationStats().linked,"unprotected edge");
        a.gate=nullptr;
        cluster.gate=0;
        cluster.publishCodePages();
        auto& version=cluster.codePages[guest>>12];
        check((version&1) && b.stamp!=stamp,"stale writable alias");
        cluster.gate=1;
        a.gate=&cluster.gate;
        auto used=run();
        check(used>=1001 && used<=1025 && a.translationStats().linked>250 &&
              a.q[AX]==2*(used/6)+(used%6!=0),"protected linked count");
#if defined(__aarch64__)
        check(a.translationStats().nativeLinks>250,"concurrent BR not taken");
#endif
        cluster.gate=busRequest+1;
        check(run()==2 && a.ip==guest+48,"protected chain ignored bus request");
        a.gate=nullptr;
        cluster.gate=2;
        b.gate=&cluster.gate;
        b.store(alias+57,1,0);
        check(b.reserved && !(version&1) && !ram[guest+57],"alias failed to stop chain");
        b.release();
        b.gate=nullptr;
        cluster.gate=1;
        a.gate=&cluster.gate;
        check(run()==2 && a.ip==guest+48,"cross-core suffix edit");
        a.gate=nullptr;
        cluster.gate=0;
        cluster.publishCodePages();
        check(version&1,"failed to protect again");
        // A parked device may edit a page without clearing protection.
        // Both the key and bytes beyond it must be rechecked on re-entry.
        ram[guest+2]=0xc1;
        a.gate=&cluster.gate;
        cluster.gate=1;
        check(!run(),"device edit reused native chain");
        a.gate=nullptr;
        cluster.gate=0;
        auto protect=[&](){
            b.gate=nullptr;
            cluster.gate=0;
            a.pendingCode[0]=guest>>12;a.pendingCount=1;
            cluster.publishCodePages();
            check(version&1,"write test missing guard");
            cluster.gate=2;
            b.gate=&cluster.gate;
        };
        protect();
        auto old=b.lockedUpdate({-1,alias+2},1,[](u64 x){return x-1;});
        check(old==0xc1 && ram[guest+2]==0xc0 && b.reserved && !(version&1),
              "locked write skipped page invalidation");
        b.release();
        protect();
        b.q[DI]=alias;b.q[CX]=24;b.q[AX]=0x91;
        LongCpu::Pref pref;
        pref.rep=3;
        b.strings(0xaa,pref);
        check(b.reserved && !(version&1) && !b.q[CX] && ram[guest+23]==0x91,
              "REP write skipped page invalidation");
        b.release();
        protect();
        b.store((alias&~4095u)-1,2,0x1234);
        check(b.reserved && !(version&1) && ram[guest&~4095u]==0x12,
              "split store skipped page invalidation");
        b.release();
        protect();
        put64(ram+0x3008,0x81);
        b.cr0|=0x10000;
        b.reset();
        bool fault=false;
        try{b.store(alias,1,0);}catch(Fault f){fault=f.number==14 && (f.code&3)==3;}
        check(fault && (version&1) && !b.reserved && ram[guest]==0x91,"write ignored CR0.WP");
        b.gate=nullptr;
        cluster.gate=0;
    }
    void linkedGuard(){
        auto machine=std::make_unique<Machine>(4);
        machine->translateBlocks=true;
        LongCpu cpu{*machine,guest,0};
        cpu.enableTranslation();
        (void)cpu.translate(guest,false,false,true);
        (void)cpu.ramPage(data,false);
        check(cpu.selectCodePage(),"linked guard execute page");
        auto* ram=machine->ram.data();
        const u8 read[]={0x48,0x8b,0x06,0xe9,40,0,0,0};
        const u8 step[]={0x48,0x83,0xc6,8,0x48,0xff,0xc9,0xe9,0xc4,0xff,0xff,0xff};
        std::memcpy(ram+guest,read,sizeof(read));
        std::memcpy(ram+guest+48,step,sizeof(step));
        for(unsigned i=0;i<320;++i){
            cpu.ip=guest+(i%2)*48;cpu.q[SI]=data;
            cpu.blocks->execute(cpu,24);
        }
        cpu.ip=guest;cpu.entering=true;cpu.q[SI]=data+4096-32;cpu.q[CX]=4;cpu.flags=2;
        put64(ram+data+4096-8,0x9512);
        // The fourth DEC sets ZF. The next load must fail before retiring
        // anything and must preserve those predecessor flags.
        unsigned n=cpu.accelerate(512);
        check(n==20 && !cpu.entering && cpu.ip==guest && cpu.q[CX]==0 &&
              cpu.q[SI]==data+4096 && cpu.q[AX]==0x9512 && (cpu.flags&ZF),
              "linked first-instruction guard clobbered flags or IP");
    }
    void armFaults(){
        auto vm=std::make_unique<Machine>(4);
        auto a=std::make_unique<Arm64>(*vm);
        auto* mem=vm->ram.data();
        // T0SZ=39 starts at L2. Map the first 2 MiB, omit the second.
        a->sctlr|=1;
        a->tcr=39;
        a->ttbr[0]=Arm64::base+0x1000;
        a->vbar=0x40000;
        put64(mem+0x1000,Arm64::base|0x401);
        constexpr u64 addr=0x200000,pc=0x8000;
        auto run=[&](u32 op,u64 target){
            put32(mem+pc,op);
            put64(mem+addr-8,0xcafe);
            a->x[0]=11;a->x[1]=target;a->x[2]=13;
            a->vec[0]={17,19};
            a->exclusive=123;
            a->pc=pc;a->ps=0x3c5;
            a->run(1);
            check(!vm->stopped,"unexpected ARM abort: "+vm->error);
        };
        auto fault=[&](bool write,unsigned code){
            check(a->pc==a->vbar+0x200 && a->elr==pc && a->far==addr && a->spsr==0x3c5 &&
                  a->esr==(0x96000000u|(write?64u:0u)|code) && a->exclusive==~0ULL,
                  "ARM data abort state");
            check(a->x[0]==11 && a->x[2]==13 && a->vec[0].lo==17 && a->vec[0].hi==19 &&
                  le64(mem+addr-8)==0xcafe,"ARM fault partially committed");
        };
        for(u32 op:{0xf8408420u,0xf8008420u,0xc85ffc20u}){ // post-index LDR/STR, LDAXR
            run(op,addr);
            fault(op==0xf8008420u,6);
            check(a->x[1]==addr,"post-index writeback on abort");
        }
        for(u32 op:{0xa8c10820u,0xa8810820u,0x3dc00020u,0x3d800020u}){ // LDP/STP, LDR/STR Q
            run(op,addr-8);
            fault(!(op&(1u<<22)),6);
            check(a->x[1]==addr-8,"split writeback on abort");
        }
        a->pc=addr;a->run(1);
        check(a->far==addr && a->elr==addr && a->esr==0x86000006 && a->pc==a->vbar+0x200,
              "ARM instruction abort");
        run(0xd5087801,addr); // AT S1E1R, X1 must only report PAR_EL1
        check(a->par==13 && a->pc==pc+4 && a->esr==0x86000006 && a->elr==addr &&
              a->exclusive==123,"ARM translation probe changed exception state");
        put64(mem+0x1008,(Arm64::base+addr)|0x481); // read-only
        run(0xf9000020,addr);
        fault(true,14);
        put64(mem+0x1008,(Arm64::base+addr)|0x401);
        run(0xf9000020,addr);
        check(a->pc==pc+4 && le64(mem+addr)==11,"ARM fault cached as translation");
        put64(mem+addr,0x87654321fedcba98ULL);
        run(0xf9400020,addr);
        check(a->x[0]==0x87654321fedcba98ULL,"ARM cold scalar read");
        run(0x39800020,addr); // LDRSB X0,[X1] hits the checked read entry
        check(a->x[0]==u64(-104),"ARM signed scalar cache hit");
        run(0xf8400820,addr); // LDTR X0,[X1] may not reuse EL1 permission
        fault(false,14);
        put64(mem+0x1008,0);
        a->invalidate();
        run(0xf9400020,addr);
        fault(false,6);
        run(0xf9000020,addr);
        fault(true,6);
        check(le64(mem+addr)==0x87654321fedcba98ULL,"ARM stale write entry");
    }
    void tests(){
        armFaults();
        crossPage();
        ranges();
        armConditions();
        terminalConditions();
        nativeLoops();
        loop();
        forwardJumps();
        arenaPages();
        shortNearTrace();pageChain();concurrentChain();protectedTurns();indirectTurns();desktopOps();linkedGuard();
        sourceValidation(false);sourceValidation(true);
        m2->translateBlocks=true;
        native.enableTranslation();
        native.codeTag=guest&~4095;
        native.code=m2->ram.data()+native.codeTag;
        (void)native.ramPage(data,false);
        (void)native.ramPage(data,true);
        for(unsigned i=0;i<44000;++i)verify(i);
        Translator::Plan p;
        const u8 ops[]={0x83,0xc0,1,0x89,0x06,0x31,0xd2,0xeb,0};
        std::copy_n(ops,sizeof(ops),p.source.data());
        check(p.decode(40),"side exit decode");
        Registers initial{};
        initial.q[AX]=0xffffffff;initial.q[SI]=data;
        u32 result=arm(p,initial,2);
        check((result&65535)==0x301 && (result>>16&ZF),"ARM64 exit before failed store");
#ifdef LAYER_CPU_PROFILE
        check(((result>>28)&7)==1,"ARM64 translation miss attribution");
#endif
        std::memcpy(m2->ram.data()+guest,ops,sizeof(ops));
        initial.q[SI]=data+1;
        check((arm(p,initial)&127)==4,"ARM64 packed store");
        p.shared=true;
        check((arm(p,initial)&127)==1,"ARM64 shared unaligned exit");
#ifdef LAYER_CPU_PROFILE
        check(((arm(p,initial)>>28)&7)==2,"ARM64 alignment attribution");
#endif
        p.shared=false;
        initial.q[SI]=data+4093;
        check((arm(p,initial)&127)==1,"ARM64 page split exit");
#ifdef LAYER_CPU_PROFILE
        check(((arm(p,initial)>>28)&7)==4,"ARM64 split attribution");
#endif
        memoryModes();
        native.codeTag=guest&~4095;
        native.code=m2->ram.data()+native.codeTag;
        (void)native.ramPage(data,true);
        std::memcpy(m2->ram.data()+guest,ops,sizeof(ops));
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
        std::cout<<"44000 translated x86-64 blocks checked on host and simulated ARM64, "
                    "packed loads, mode switches and page chains OK\n";
    }

    static void run(){std::make_unique<TranslationTest>()->tests();}
};
} // namespace layer

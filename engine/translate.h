#pragma once
#include "vm.h"

namespace layer {
// The decoder and both native backends agree on this small straight-line IR.
// A generated entry returns the retired count in bits 0:7, the byte length
// in 8:15 and the arithmetic flags in 16:27. A64 may return the number of
// additional, fully retired self-edges in 32:63. The caller supplies an
// instruction budget after accounting for the first block.
class Translator {
  public:
    using Op=LongCpu::Cached;
    static constexpr unsigned limit=24,maxBytes=96;
    struct Node {
        Op insn;
        unsigned at=0;
        unsigned flags=0; // arithmetic bits needed by a later use or an exit
        bool memory=false;
        bool write=false;
        bool stack=false;
        bool atomic=false;
        bool preserveCarry=false;
        bool consumesCarry=false;
        unsigned branchMask=0;
        unsigned conditionMask() const {
            // For signed tests the emitter folds OF into SF first.
            constexpr unsigned masks[]={OF,CF,ZF,CF|ZF,SF,PF,SF,SF|ZF};
            return masks[insn.fn>>1];
        }
        unsigned span=1,part=0;
        // A range head checks [address - before, address - before + extent).
        // Each continuation advances the already validated host pointer.
        u16 before=0,extent=0;
        i16 delta=0;
        bool continuation=false;
        // An aligned vector move is not interchangeable with MOVDQU/UPS.
        // Concurrent packed transfers are two independently ordered words.
        unsigned alignment(bool shared) const {
            if(atomic || insn.alignedMove())return insn.width;
            if(!shared)return 1;
            return insn.unalignedMove()?8:insn.width;
        }
        unsigned offset(unsigned reg) const {
            return insn.width==1 && !insn.prefix && reg>=4 && reg<8 ? (reg-4)*8+1:reg*8;
        }
    };
    // A taken forward branch can leave a trace early. Its count uses bit
    // 7 to distinguish a completed branch from a memory guard side exit.
    static constexpr unsigned taken=128;
    // Only meaningful on a completed terminal Jcc. Generated A64 code
    // resolves the condition while the host NZCV can still be live.
    static constexpr u32 a64Jump=1u<<31;
    struct Plan {
        std::array<Node,limit> nodes{};
        std::array<u8,maxBytes+16> source{};
        unsigned count=0,length=0;
        // Part of the cache key. A CPU with sleeping siblings may use the
        // exclusive version, but never while a parallel dispatch is active.
        bool shared=false,vectors=false;
        i32 jump=0;
        u8 condition=0; // 1..16 condition code, 17 relative, 18 register or stack
        bool decode(unsigned available);
    };
    struct Buffer {
        static constexpr unsigned edgeOffset=16;
        std::array<u8,8192> bytes;
        unsigned used=0;
        bool good=true,edge=false;
        void byte(unsigned b){
            if(used<bytes.size())bytes[used++]=u8(b);
            else good=false;
        }
        void word(u32 v){
            if(used+4<=bytes.size()){
                put32(bytes.data()+used,v);used+=4;
            } else good=false;
        }
        void patch(unsigned at,u32 v){
            if(at+4<=used)put32(bytes.data()+at,v);
            else good=false;
        }
    };
    static bool x64(const Plan&,Buffer&);
    static bool a64(const Plan&,Buffer&,bool allowLse=true);
    static bool compile(LongCpu&,BlockCache&,BlockCache::Entry&);
};
} // namespace layer

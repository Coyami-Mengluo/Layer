#include "vm.h"

namespace layer {
// The block compiler can implement a larger subset than the scalar cache.
// Only accept known SSE/SSE2 encodings. Normalize the PS/PD bitwise aliases
// to their integer equivalents, keeping the memory address fields intact.
bool LongCpu::Cached::packed(u8 mandatory,u8 op,bool direct,bool wide,const u8*& p) {
    if((mandatory==0xf2 || mandatory==0xf3) &&
       (op==0x58 || op==0x59 || op==0x5c || op==0x5e)){
        kind=XmmFloat;
        width=mandatory==0xf3?4:8;
        big=direct;
        fn=op;
        return true;
    }
    if((op==0x12 || op==0x13 || op==0x16 || op==0x17) &&
       ((!direct && (!mandatory || mandatory==0x66)) || (!mandatory && !(op&1)))){
        // MOVLPS/PD and MOVHPS/PD. Register 0F 12 is MOVHLPS.
        kind=XmmHalf;
        width=8;
        big=direct;
        fn=op;
        return true;
    }
    if(mandatory==0x66 && (op==0x6e || op==0x7e)){
        kind=op==0x6e?XmmGprLoad:XmmGprStore;
        big=direct;
        width=wide?8:4;
        return true;
    }
    bool scalar=(mandatory==0xf2 || mandatory==0xf3) && (op==0x10 || op==0x11);
    if(scalar || (mandatory==0xf3 && op==0x7e) || (mandatory==0x66 && op==0xd6)){
        kind=(op==0x10 || op==0x7e)?XmmLowLoad:XmmLowStore;
        big=direct;
        width=scalar && mandatory==0xf3?4:8;
        fn=scalar && direct; // MOVSS/SD register forms preserve the high lanes.
        return true;
    }
    if(mandatory==0x66 && op>=0x71 && op<=0x73 && direct &&
       (fn==2 || fn==6 || (fn==4 && op!=0x73))){
        kind=XmmShift;
        big=8u<<(op&3);
        width=16;
        a=b; // ModR/M.reg selects the shift, r/m is the destination.
        value=*p++;
        return true;
    }
    if((!mandatory || mandatory==0x66) && (op==0x14 || op==0x15)){
        // UNPCKL/HPS and UNPCKL/HPD are exact bit interleaves, including
        // NaNs. Reuse the dword/qword ZIP paths in both native backends.
        op=mandatory?(op==0x14?0x6c:0x6d):(op==0x14?0x62:0x6a);
    }else if((!mandatory || mandatory==0x66) && op>=0x54 && op<=0x57){
        constexpr u8 logic[]={0xdb,0xdf,0xeb,0xef};
        op=logic[op-0x54];
    }else if((!mandatory || mandatory==0x66) &&
             (op==0x58 || op==0x59 || op==0x5c || op==0x5e)){
        value=mandatory==0x66; // packed doubles
    }else if(!mandatory && op==0xc6){
        value=*p++;
    }else if(mandatory==0x66){
        switch(op){
            case 0x70:value=*p++;break;
            case 0x60:case 0x61:case 0x62:case 0x68:case 0x69:case 0x6a:case 0x6c:case 0x6d:
            case 0x64:case 0x65:case 0x66:case 0x74:case 0x75:case 0x76:
            case 0xd4:case 0xd5:case 0xda:case 0xdb:case 0xde:case 0xdf:
            case 0xea:case 0xeb:case 0xee:case 0xef:
            case 0xf8:case 0xf9:case 0xfa:case 0xfb:case 0xfc:case 0xfd:case 0xfe:break;
            default:return false;
        }
    }else if(mandatory || op!=0x5b)return false;
    kind=XmmPacked;
    fn=op;
    big=direct;
    width=16;
    return true;
}

// Called with at least 15 available bytes on one translated page. This
// bounded parser reads at most one segment, one mandatory prefix, one REX,
// one opcode pair, ModR/M, SIB, one displacement and one immediate. The
// optional second tag word covers long TLS references and MOVABS.
void LongCpu::Cached::parse(const u8* ptr, u64 raw, bool compat32, bool native) {
    *this = Cached{};
    bytes = raw;
    compat = compat32;
    const u8* p = ptr;
    u8 op = *p++;
    // ENDBR32/64 are no-ops when CET is unavailable.
    if ((u32(raw) & 0xfeffffffu) == 0xfa1e0ff3u) {
        kind = Nop;
        length = 4;
        return;
    }
    // GNU alignment padding. Restrict the extra prefixes to the canonical
    // eight-byte NOP and the 12 bytes tracked by the decoded cache.
    if(!compat && (op==0x66 || op==0x2e)){
        unsigned n=0;
        while(n<4 && ptr[n]==0x66)++n;
        if(n<4 && ptr[n]==0x2e)++n;
        if(le32(ptr+n)==0x00841f0f){
            kind=Nop;length=u8(n+8);
            if(length>8)suffix=le32(ptr+8);
            return;
        }
    }
    if(!compat && (op==0x64 || op==0x65 || op==0x3e)){
        if(op!=0x3e)segment=op;
        op=*p++;
    }
    u8 mandatory = 0;
    if (op == 0x66 || op == 0xf0 || op == 0xf2 || op == 0xf3) {
        mandatory = op;
        op = *p++;
    }
    Pref pref;
    if (!compat && (op & 0xf0) == 0x40) {
        pref.rex = op;
        prefix = true;
        op = *p++;
    }
    // Only these word forms can share the normal decoder. Relative jumps,
    // stack operations and SIMD prefixes have their own operand sizes.
    if(mandatory==0x66 && ((op<0x40 && (op&7)<=5) || op==0x81 || op==0x83 ||
       op==0x85 || op==0x89 || op==0x8b || op==0x8d || op==0x90 || op==0xa9 ||
       (op>=0xb8 && op<=0xbf) || op==0xc7 || op==0xf7)){
        pref.opsize=true;
        mandatory=0;
    }
    bool locked=mandatory==0xf0 && (op==0x87 || (op==0x0f && (*p==0xb1 || *p==0xc1)));
    if(mandatory==0xf0 && !locked)return;
    if (mandatory && !locked && !(mandatory == 0xf2 && op == 0xff) && !(op == 0x0f && (*p & 0xf0) != 0x80))
        return;
    width = (op & 1) ? pref.size() : 1;
    auto dword = [&] {
        auto v = le32(p);
        p += 4;
        return i32(v);
    };
    auto immediate = [&] {
        if(width!=2)return dword();
        i32 v=le16(p);
        p+=2;
        return v;
    };
    u8 k = (op & 7) | pref.B();
    if (compat && (op & 0xf0) == 0x40) {
        kind = IncDec;
        a = k;
        fn = (op & 8) ? 5 : 0;
        width = 4;
    } else if ((op < 0x40 && (op & 6) == 4) || (op & 0xfe) == 0xa8) {
        kind = op < 0x40 ? Immediate : TestBits;
        fn = op >> 3;
        value = op & 1 ? immediate() : i8(*p++);
    } else if ((op & 0xf0) == 0x70) {
        kind = Cond;
        fn = op & 15;
        value = i8(*p++);
    } else if (op == 0xe8 || op == 0xe9 || op == 0xeb) {
        value = op == 0xeb ? i8(*p++) : dword();
        kind = op == 0xe8 ? Call : Jump;
    } else if ((op & 0xf0) == 0x50) {
        a = k;
        kind = (op & 8) ? PopReg : PushReg;
    } else if (op == 0xc3) {
        kind = Return;
    } else if (op == 0x90 && !k) {
        kind = Nop;
    } else if (op==0x99 && !mandatory){
        kind=SignPair;
        width=pref.size();
    } else if (op==0x98 && !mandatory){
        kind=Extend;
        a=b=AX;
        big=pref.size();
        width=big/2;
        fn=9;
    } else if ((op & 0xf0) == 0xb0) {
        a = k;
        width = (op & 8) ? pref.size() : 1;
        value = (op & 8) ? immediate() : *p++;
        if(width==8){disp=dword();big=8;}
        kind = Literal;
    } else if (op==0x0f && !mandatory && (*p & 0xf8)==0xc8){
        kind=ByteSwap;
        a=(*p++ & 7) | pref.B();
        width=pref.size();
    } else if (op == 0x0f && (*p & 0xf0) == 0x80) {
        fn = *p++ & 15;
        value = dword();
        kind = Cond;
    } else {
        u8 ext = op == 0x0f ? *p++ : 0;
        u8 m = *p++, mod = m >> 6, rm = m & 7;
        a = pref.reg(m);
        b = rm | pref.B();
        fn = (m >> 3) & 7;
        if (mod != 3) {
            if (rm == 4) {
                u8 sib = *p++;
                scale = sib >> 6;
                index = ((sib >> 3) & 7) | pref.X();
                if (index == 4)
                    index = 16;
                rm = sib & 7;
                b = rm | pref.B();
                if (!mod && rm == 5) {
                    b = 16;
                    disp = dword();
                }
            } else if (!mod && rm == 5) {
                b = compat ? 16 : 17; // Absolute in 32-bit code, RIP-relative in 64-bit code.
                disp = dword();
            }
            if (mod == 1)
                disp = i8(*p++);
            if (mod == 2)
                disp = dword();
        }
        if(locked || (op==0x87 && !mandatory)){
            if(mod==3)return;
            kind=op==0x87?Exchange:ext==0xc1?LockedAdd:LockedCompare;
        }else if(!mandatory && (op==0x69 || op==0x6b || (op==0x0f && ext==0xaf))){
            kind=Multiply;
            big=mod==3;
            fn=op!=0x0f;
            if(fn)value=op==0x69?dword():i8(*p++);
        }else if(op==0x0f && ext==0x1f && (!mandatory || mandatory==0x66)){
            kind=Nop;
        }else if ((op==0xff || op==0xfe) && fn<2 && !mandatory){
            kind=mod==3?IncDec:IncMem;
            a=b;
            fn=fn?5:0;
        }else if (op == 0xff && (fn == 2 || fn == 4)) {
            kind = Indirect;
            big = mod == 3;
        } else if (op == 0x0f && (mandatory == 0x66 || mandatory == 0xf3) &&
                   (ext == 0x6f || ext == 0x7f)) {
            kind = ext == 0x6f ? XmmLoad : XmmStore;
            fn = mandatory == 0x66; // MOVDQA vs MOVDQU
            big = mod == 3;
        } else if (op == 0x0f && (!mandatory || mandatory == 0x66) &&
                   (ext == 0x10 || ext == 0x11 || ext == 0x28 || ext == 0x29)) {
            kind = ext & 1 ? XmmStore : XmmLoad;
            fn = ext >= 0x28; // MOVAP[S/D] vs MOVUP[S/D]
            big = mod == 3;
        } else if (native && op==0x0f && packed(mandatory,ext,mod==3,pref.rex&8,p)) {
            // Decoded by the block-only SSE2 whitelist.
        } else if (mandatory == 0x66 && op == 0x0f && mod == 3) {
            if (ext == 0xef)
                kind = XmmXor;
            if (ext == 0x74)
                kind = XmmEqual;
            if (ext == 0xda)
                kind = XmmMin;
            if (ext == 0xd7)
                kind = XmmMask;
        } else if (mandatory) {
            return;
        } else if (op == 0x0f && (ext == 0xbc || ext == 0xbd)) {
            kind = BitScan;
            width = pref.size();
            big = mod == 3;
            fn = ext & 1;
        } else if (op >= 0x88 && op <= 0x8b) {
            if (mod == 3) {
                if (!(op & 2))
                    std::swap(a, b);
                kind = Mov;
            } else
                kind = op & 2 ? Load : Store;
        } else if (op == 0x8d && mod != 3) {
            kind = Lea;
        } else if (op == 0x0f && (ext & 0xf6) == 0xb6) {
            kind = Extend;
            width = 1 + (ext & 1);
            big = pref.size();
            fn = (ext & 8) | (mod == 3);
        } else if (op == 0x0f && (ext & 0xf0) == 0x90) {
            kind = SetIf;
            width=1;
            fn=ext&15;
            big=mod==3;
            a=b;
        } else if (op == 0x0f && (ext & 0xf0) == 0x40) {
            kind = MoveIf;
            fn = ext & 15;
            big = mod == 3;
        } else if (op == 0x63 && !compat) {
            kind = Extend;
            width = 4;
            big = pref.size();
            fn = 8 | (mod == 3);
        } else if (op < 0x40 && (op & 7) < 4) {
            fn = op >> 3;
            if (mod == 3) {
                kind = Binary;
                if (!(op & 2))
                    std::swap(a, b);
            } else
                kind = (op & 2) ? BinaryFromMem : BinaryToMem;
        } else if (op == 0x83 || op == 0x81 || op == 0x80) {
            kind = mod == 3 ? Immediate : ImmediateMem;
            a = b;
            value = op == 0x81 ? immediate() : i8(*p++);
        } else if (op == 0x84 || op == 0x85) {
            kind = mod == 3 ? Test : TestMem;
        } else if (op==0xf7 && fn>=6 && !mandatory){
            kind=Divide;
            big=mod==3;
        } else if ((op==0xf6 || op==0xf7) && mod==3 && (fn==2 || fn==3)){
            kind=fn==2?Invert:Negate;
            a=b;
            fn=5;
        } else if ((op == 0xf6 || op == 0xf7) && fn == 0) {
            kind = mod == 3 ? TestBits : TestBitsMem;
            a = b;
            value = op & 1 ? immediate() : i8(*p++);
        } else if ((op & 0xfe) == 0xc6 && fn == 0) {
            a = b;
            value = op & 1 ? immediate() : i8(*p++);
            kind = mod == 3 ? Literal : StoreLiteral;
        } else if (mod == 3 && ((op & 0xfc) == 0xd0 || (op & 0xfe) == 0xc0)) {
            kind = Shift;
            a = b;
            value = op < 0xd0 ? *p++ : op & 2 ? -1 : 1;
        }
    }
    length = u8(p - ptr);
    if(length>12)kind=Slow;
    else if(length>8)suffix=le32(ptr+8);
}

} // namespace layer

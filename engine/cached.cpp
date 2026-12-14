#include "vm.h"

namespace layer {
// Called with at least 15 available bytes on one translated page. This
// bounded parser reads at most one segment, one mandatory prefix, one REX,
// one opcode pair, ModR/M, SIB, one displacement and one immediate. The
// optional second tag word covers long TLS references and MOVABS.
void LongCpu::Cached::parse(const u8* ptr, u64 raw, bool compat32) {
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
    if(!compat && (op==0x64 || op==0x65 || op==0x3e)){
        if(op!=0x3e)segment=op;
        op=*p++;
    }
    u8 mandatory = 0;
    if (op == 0x66 || op == 0xf2 || op == 0xf3) {
        mandatory = op;
        op = *p++;
    }
    Pref pref;
    if (!compat && (op & 0xf0) == 0x40) {
        pref.rex = op;
        prefix = true;
        op = *p++;
    }
    // Do not interpret the operand-size prefix as an ordinary dword op.
    if (mandatory && !(mandatory == 0xf2 && op == 0xff) && !(op == 0x0f && (*p & 0xf0) != 0x80))
        return;
    width = (op & 1) ? pref.size() : 1;
    auto dword = [&] {
        auto v = le32(p);
        p += 4;
        return i32(v);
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
        value = op & 1 ? dword() : i8(*p++);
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
    } else if ((op & 0xf0) == 0xb0) {
        a = k;
        width = (op & 8) ? pref.size() : 1;
        value = (op & 8) ? dword() : *p++;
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
        if ((op==0xff || op==0xfe) && fn<2 && !mandatory){
            kind=mod==3?IncDec:IncMem;
            a=b;
            fn=fn?5:0;
        }else if (op == 0xff && (fn == 2 || fn == 4)) {
            kind = Indirect;
            big = mod == 3;
        } else if (op == 0x0f && (mandatory == 0x66 || mandatory == 0xf3) &&
                   (ext == 0x6f || ext == 0x7f)) {
            kind = ext == 0x6f ? XmmLoad : XmmStore;
            big = mod == 3;
        } else if (op == 0x0f && (!mandatory || mandatory == 0x66) &&
                   (ext == 0x10 || ext == 0x11 || ext == 0x28 || ext == 0x29)) {
            kind = ext & 1 ? XmmStore : XmmLoad;
            big = mod == 3;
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
        } else if (op == 0x0f && ext == 0x1f) {
            kind = Nop;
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
            value = op == 0x81 ? dword() : i8(*p++);
        } else if (op == 0x84 || op == 0x85) {
            kind = mod == 3 ? Test : TestMem;
        } else if ((op==0xf6 || op==0xf7) && mod==3 && (fn==2 || fn==3)){
            kind=fn==2?Invert:Negate;
            a=b;
            fn=5;
        } else if ((op == 0xf6 || op == 0xf7) && fn == 0) {
            kind = mod == 3 ? TestBits : TestBitsMem;
            a = b;
            value = op & 1 ? dword() : i8(*p++);
        } else if ((op & 0xfe) == 0xc6 && fn == 0) {
            a = b;
            value = op & 1 ? dword() : i8(*p++);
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

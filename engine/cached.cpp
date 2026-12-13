#include "vm.h"

namespace layer {
// Called with at least 15 available bytes on one translated page. This
// bounded parser reads at most one REX, one opcode pair, ModR/M, SIB,
// one displacement and one immediate. Only cache lengths up to 8 bytes.
// Decoded forms of common integer operations. The general interpreter
// handles page boundaries, segment prefixes and uncommon encodings.
void LongCpu::Cached::parse(const u8* ptr, u64 raw, bool compat32) {
    *this = Cached{};
    bytes = raw;
    compat = compat32;
    const u8* p = ptr;
    u8 op = *p++;
    Pref pref;
    if (!compat && (op & 0xf0) == 0x40) {
        pref.rex = op;
        prefix = true;
        op = *p++;
    }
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
    } else if ((op & 0xf0) == 0xb0 && (!(op & 8) || pref.size() == 4)) {
        a = k;
        width = (op & 8) ? 4 : 1;
        value = (op & 8) ? dword() : *p++;
        kind = Literal;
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
        if (op >= 0x88 && op <= 0x8b) {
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
    if (length > 8)
        kind = Slow;
}

} // namespace layer

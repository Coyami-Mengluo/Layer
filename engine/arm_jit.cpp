#include "arm64.h"
#include "native.h"
#include "vm.h"
#include <array>
#include <cstddef>
#include <cstring>
#include <vector>

namespace layer {
#if defined(__aarch64__)
namespace {

struct Arm64Env {
    const void* fastRead;
    const void* fastWrite;
    const void* jumpTable;
    const u8* ram;
    const u8* watched;
    u64 token;          // fastStamp | user
    u32 spSel;
    u32 budget;
};

struct alignas(32) FastJump {
    u64 pc = ~0ULL;
    const u8* target = nullptr;
    u64 domain = 0;
    u64 instructions = 0;
};
static_assert(sizeof(FastJump) == 32);

// Host register map inside ARM64->ARM64 JIT blocks:
//   X0..X7   = Guest X0..X7  (PERMANENTLY PINNED across all blocks!)
//   X8       = Guest SP      (PERMANENTLY PINNED across all blocks!)
//   X9       = Guest X29/FP  (PERMANENTLY PINNED across all blocks!)
//   X10      = Guest X30/LR  (PERMANENTLY PINNED across all blocks!)
//   X11..X13 = 3-slot dynamic cache for Guest X8..X28
//   X14, X15, X25, X28 = scratch registers (rT0..rT3)
//   X16      = current jump domain
//   X17      = FastJump* jumpTable
//   X18      = RESERVED (Android platform register - NEVER TOUCH)
//   X19      = Arm64* state
//   X20      = FastPage* fastRead
//   X21      = FastPage* fastWrite
//   X22      = u64 token (fastStamp | user)
//   X23      = const Arm64Env* (shared physical page guards)
//   X24      = saved NZCV scratch (rNzcv)
//   W26      = remaining budget (signed)
//   W27      = retired guest instructions
//   X30      = trampoline return address (preserved across all block chains!)

constexpr unsigned rSp = 8, rFp = 9, rLr = 10;
constexpr unsigned rT0 = 14, rT1 = 15, rT2 = 25, rT3 = 28;
constexpr unsigned rJmpTbl = 17;
constexpr unsigned rState = 19, rFastRead = 20, rFastWrite = 21, rToken = 22, rEnv = 23, rNzcv = 24;
constexpr unsigned rBudget = 26, rRetired = 27;
constexpr unsigned rZr = 31;

constexpr unsigned jumpBits = 14;
constexpr unsigned jumpBuckets = 1u << jumpBits;
constexpr unsigned jumpShift = jumpBits + 2;

struct Buf {
    std::array<u32, 4096> code{};
    unsigned used = 0;
    bool ok = true;

    void emit(u32 insn) {
        if (used >= code.size()) { ok = false; return; }
        code[used++] = insn;
    }
    void patch(unsigned at, u32 insn) {
        if (at < used) code[at] = insn;
    }
    void movImm64(unsigned rd, u64 val) {
        if (val <= 0xffff) {
            emit(0xd2800000u | (u32(val) << 5) | rd);
            return;
        }
        bool first = true;
        for (unsigned i = 0; i < 4; ++i) {
            u32 hw = u32((val >> (i * 16)) & 0xffffu);
            if (hw == 0 && !first) continue;
            if (first) {
                emit(0xd2800000u | (i << 21) | (hw << 5) | rd);
                first = false;
            } else {
                emit(0xf2800000u | (i << 21) | (hw << 5) | rd);
            }
        }
        if (first) emit(0xd2800000u | rd);
    }
    void ldr64(unsigned rd, unsigned rn, unsigned byteOff) {
        emit(0xf9400000u | ((byteOff >> 3) << 10) | (rn << 5) | rd);
    }
    void str64(unsigned rd, unsigned rn, unsigned byteOff) {
        emit(0xf9000000u | ((byteOff >> 3) << 10) | (rn << 5) | rd);
    }
    void ldr32(unsigned rd, unsigned rn, unsigned byteOff) {
        emit(0xb9400000u | ((byteOff >> 2) << 10) | (rn << 5) | rd);
    }
    void str32(unsigned rd, unsigned rn, unsigned byteOff) {
        emit(0xb9000000u | ((byteOff >> 2) << 10) | (rn << 5) | rd);
    }
    void addImm64(unsigned rd, unsigned rn, u32 imm12) {
        emit(0x91000000u | ((imm12 & 4095u) << 10) | (rn << 5) | rd);
    }
    void subImm64(unsigned rd, unsigned rn, u32 imm12) {
        emit(0xd1000000u | ((imm12 & 4095u) << 10) | (rn << 5) | rd);
    }
    void addImm32(unsigned rd, unsigned rn, u32 imm12) {
        emit(0x11000000u | ((imm12 & 4095u) << 10) | (rn << 5) | rd);
    }
    void subImm32(unsigned rd, unsigned rn, u32 imm12) {
        emit(0x51000000u | ((imm12 & 4095u) << 10) | (rn << 5) | rd);
    }
};

static i64 sext(u64 v, unsigned bits) {
    u64 signBit = 1ULL << (bits - 1);
    u64 m = bits >= 64 ? ~0ULL : ((1ULL << bits) - 1);
    return i64(((v & m) ^ signBit) - signBit);
}

// Guest register resolver:
//   X0..X7 -> X0..X7 (pinned)
//   SP     -> X8     (pinned)
//   X29    -> X9     (pinned)
//   X30    -> X10    (pinned)
//   X8..X28 -> 3-slot dynamic cache in X11..X13
struct RegCache {
    Buf& b;
    unsigned offX;
    struct Slot {
        int guest = -1; // -1 = empty, 8..28 = guest Xn
        bool dirty = false;
        unsigned age = 0;
    };
    std::array<Slot, 3> slots{}; // Host X11, X12, X13
    unsigned clock = 0;

    static int pinnedHost(unsigned g, bool allowSp) {
        if (g < 8) return int(g);
        if (g == 29) return int(rFp);
        if (g == 30) return int(rLr);
        if (g == 31) return allowSp ? int(rSp) : int(rZr);
        return -1;
    }

    int find(int g) const {
        for (int i = 0; i < 3; ++i)
            if (slots[i].guest == g) return i;
        return -1;
    }
    void storeSlot(int i) {
        if (!slots[i].dirty || slots[i].guest < 0) return;
        b.str64(unsigned(11 + i), rState, offX + unsigned(slots[i].guest) * 8);
        slots[i].dirty = false;
    }
    void loadSlot(int i, int g) {
        b.ldr64(unsigned(11 + i), rState, offX + unsigned(g) * 8);
    }
    int pickSlot(unsigned pinnedMask) {
        for (int i = 0; i < 3; ++i)
            if (!(pinnedMask & (1u << i)) && slots[i].guest < 0) return i;
        int best = -1;
        unsigned bestAge = UINT32_MAX;
        for (int i = 0; i < 3; ++i) {
            if (pinnedMask & (1u << i)) continue;
            if (slots[i].age < bestAge) {
                bestAge = slots[i].age;
                best = i;
            }
        }
        storeSlot(best);
        slots[best] = {};
        return best;
    }
    unsigned read(unsigned g, bool allowSp, unsigned& pinnedMask) {
        int p = pinnedHost(g, allowSp);
        if (p >= 0) return unsigned(p);
        int idx = find(int(g));
        if (idx < 0) {
            idx = pickSlot(pinnedMask);
            loadSlot(idx, int(g));
            slots[idx] = {int(g), false, ++clock};
        } else {
            slots[idx].age = ++clock;
        }
        pinnedMask |= 1u << idx;
        return unsigned(11 + idx);
    }
    unsigned write(unsigned g, bool allowSp, unsigned& pinnedMask, bool readModify = false) {
        int p = pinnedHost(g, allowSp);
        if (p >= 0) return unsigned(p);
        int idx = find(int(g));
        if (idx < 0) {
            idx = pickSlot(pinnedMask);
            if (readModify) loadSlot(idx, int(g));
            slots[idx] = {int(g), true, ++clock};
        } else {
            slots[idx].dirty = true;
            slots[idx].age = ++clock;
        }
        pinnedMask |= 1u << idx;
        return unsigned(11 + idx);
    }
    void spillAll() {
        for (int i = 0; i < 3; ++i) storeSlot(i);
    }
    void clearAll() {
        spillAll();
        for (auto& s : slots) s = {};
    }
};

} // namespace

class Arm64Jit {
    CodeArena arena, trampArena;
    const u8* trampoline = nullptr;
    std::array<FastJump, jumpBuckets> jumpTable{};
    u64 domain = 1;
    u64 sourceStamp = 0;

    struct Block {
        u64 pc = ~0ULL;
        u64 code = 0;
        u32 physPage = 0;
        u32 firstWord = 0;
        u16 count = 0;
        u16 sourceOffset = 0;
        u8 user = 0;
        u8 spSel = 0;
        u8 heat = 0;
        u8 state = 0; // 0=empty, 1=compiled, 2=refused
    };
    static constexpr unsigned tableBits = 16;
    static constexpr unsigned tableSize = 1u << tableBits;
    std::array<Block, tableSize> blocks{};
    // While a newly emitted block is still writable, interpret its first
    // traversal. Avoid immediately compiling a copy at every suffix.
    u64 pendingPc = 0;
    unsigned pendingWords = 0;

    unsigned offX, offSp, offPc, offPs, offVec;

    void buildTrampoline() {
        Buf b;
        // Trampoline(Arm64* x0, Arm64Env* x1, const u8* x2, u64 domain x3) -> u64 retired
        // Save X19..X28, X29, X30 + env ptr (spSel) on stack (112 bytes)
        b.emit(0xa9b97bfd); // STP X29, X30, [SP, #-112]!
        b.emit(0xa90153f3); // STP X19, X20, [SP, #16]
        b.emit(0xa9025bf5); // STP X21, X22, [SP, #32]
        b.emit(0xa90363f7); // STP X23, X24, [SP, #48]
        b.emit(0xa9046bf9); // STP X25, X26, [SP, #64]
        b.emit(0xa90573fb); // STP X27, X28, [SP, #80]
        b.str64(1, 31, 96); // STR X1 (env), [SP, #96]

        b.emit(0xaa0003f3); // MOV X19, X0 (state)
        b.ldr64(rFastRead, 1, offsetof(Arm64Env, fastRead));
        b.ldr64(rFastWrite, 1, offsetof(Arm64Env, fastWrite));
        b.ldr64(rJmpTbl, 1, offsetof(Arm64Env, jumpTable));
        b.emit(0xaa0103e0u | rEnv); // MOV X23, X1
        b.ldr64(rToken, 1, offsetof(Arm64Env, token));
        b.ldr32(rBudget, 1, offsetof(Arm64Env, budget));
        b.emit(0xd2800000u | rRetired); // MOV X27, #0
        b.emit(0xaa0303f0u); // MOV X16, X3 (domain)
        b.emit(0xaa0203eeu); // MOV X14, X2 (block entry)

        // Load pinned guest registers: X0..X7, SP (X8), FP/X29 (X9), LR/X30 (X10)
        b.ldr32(rT1, 1, offsetof(Arm64Env, spSel)); // W15 = spSel (0 or 1)
        b.addImm64(rT2, rState, offSp);
        b.emit(0xf86f7b28u); // LDR X8, [X25, X15, LSL #3] (SP)
        b.ldr64(rFp, rState, offX + 29 * 8);
        b.ldr64(rLr, rState, offX + 30 * 8);
        for (unsigned i = 0; i < 8; ++i)
            b.ldr64(i, rState, offX + i * 8);

        // Load guest NZCV into real hardware NZCV
        b.ldr32(rT1, rState, offPs);
        b.emit(0xd51b4200u | rT1); // MSR NZCV, X15

        // Call block entry (X14)
        b.emit(0xd63f01c0u); // BLR X14

        // Save hardware NZCV back into state->ps
        b.emit(0xd53b4200u | rT0); // MRS X14, NZCV
        b.ldr32(rT1, rState, offPs);
        b.emit(0x12006defu); // AND W15, W15, #0x0fffffff
        b.emit(0x12040dceu); // AND W14, W14, #0xf0000000
        b.emit(0x2a0e01efu); // ORR W15, W15, W14
        b.str32(rT1, rState, offPs);

        // Save pinned guest registers back to state
        for (unsigned i = 0; i < 8; ++i)
            b.str64(i, rState, offX + i * 8);
        b.str64(rFp, rState, offX + 29 * 8);
        b.str64(rLr, rState, offX + 30 * 8);
        b.ldr64(rT0, 31, 96); // LDR X14 (env), [SP, #96]
        b.ldr32(rT1, rT0, offsetof(Arm64Env, spSel));
        b.addImm64(rT2, rState, offSp);
        b.emit(0xf82f7b28u); // STR X8, [X25, X15, LSL #3] (SP)

        // Return retired count in X0
        b.emit(0xaa1b03e0u); // MOV X0, X27

        // Restore X19..X28, X29, X30
        b.emit(0xa94573fb); // LDP X27, X28, [SP, #80]
        b.emit(0xa9446bf9); // LDP X25, X26, [SP, #64]
        b.emit(0xa94363f7); // LDP X23, X24, [SP, #48]
        b.emit(0xa9425bf5); // LDP X21, X22, [SP, #32]
        b.emit(0xa94153f3); // LDP X19, X20, [SP, #16]
        b.emit(0xa8c77bfd); // LDP X29, X30, [SP], #112
        b.emit(0xd65f03c0u); // RET

        u64 at = trampArena.publish(reinterpret_cast<const u8*>(b.code.data()), b.used * 4);
        if (at != UINT64_MAX && trampArena.seal())
            trampoline = trampArena.entry(at);
    }

    // A failed memory access exits before the next guest instruction.
    // A later flag writer cannot make the incoming NZCV dead here.
    void emitMmuCheck(Buf& b, bool isWrite, unsigned size,
                      std::vector<unsigned>& misses) {
        b.emit(0xd53b4200u | rNzcv); // MRS X24, NZCV

        // Page crossing check if size > 1: (va & 4095) > 4096 - size -> bail
        if (size > 1) {
            b.emit(0x92402dc0u | rT1); // AND X15, X14, #4095
            b.emit(0xf100001fu | ((4096u - size) << 10) | (rT1 << 5)); // CMP X15, #(4096-size)
            misses.push_back(b.used);
            b.emit(0); // B.HI miss
        }

        // Slot index: ((va >> 12) ^ (va >> 23)) & 2047
        b.emit(0xd34cfdc0u | rT1); // LSR X15, X14, #12
        b.emit(0xd357fdc0u | rT2); // LSR X25, X14, #23
        b.emit(0xca1901efu);       // EOR X15, X15, X25
        b.emit(0x924029efu);       // AND X15, X15, #2047

        // Load FastPage {u64 tag; u8* host;} (16 bytes)
        unsigned tlbBase = isWrite ? rFastWrite : rFastRead;
        b.emit(0x8b0f1000u | (tlbBase << 5) | rT1); // ADD X15, tlbBase, X15, LSL #4
        b.emit(0xa94071f9u); // LDP X25, X28, [X15] (X25=tag, X28=host)

        // Expected tag = (va & ~4095) | token
        b.emit(0x9274cdcfu); // AND X15, X14, #~4095
        b.emit(0xaa1601efu); // ORR X15, X15, X22 (token)
        b.emit(0xeb0f033fu); // CMP X25, X15
        misses.push_back(b.used);
        b.emit(0); // B.NE miss

        if (isWrite) {
            // X28 was derived from a validated full RAM page. Test the
            // physical page, including aliases and destinations reached
            // through a chain. A hit retries the instruction in C++.
            b.ldr64(rT2, rEnv, offsetof(Arm64Env, ram));
            b.emit(0xcb190399u); // SUB X25, X28, X25
            b.ldr64(rT1, rEnv, offsetof(Arm64Env, watched));
            b.emit(0x8b5931efu); // ADD X15, X15, X25, LSR #12
            b.emit(0x394001efu); // LDRB W15, [X15]
            b.emit(0x710001ffu); // CMP W15, #0
            misses.push_back(b.used);
            b.emit(0); // B.NE miss
        }

        // Host pointer: X14 = X28 + (X14 & 4095)
        b.emit(0x92402dc0u | rT1); // AND X15, X14, #4095
        b.emit(0x8b0f038eu);       // ADD X14, X28, X15

        b.emit(0xd51b4200u | rNzcv); // MSR NZCV, X24
    }

    // Emit block exit or fast chain via jumpTable (preserving NZCV if needed!).
    // Reserve enough budget for the entire next block before entering it.
    void emitExitOrChain(Buf& b, unsigned retiredCount, u64 fixedTarget, bool dynamicPc,
                         u64 startPc, unsigned loopHead, bool saveNzcv) {
        b.addImm32(rRetired, rRetired, retiredCount);
        b.subImm32(rBudget, rBudget, retiredCount);

        // Subtract without setting flags. A negative temporary means the
        // next iteration would overrun the slice or timer deadline.
        if (!dynamicPc && fixedTarget == startPc) {
            b.subImm32(rT1, rBudget, retiredCount);
            unsigned ex1 = b.used; b.emit(0);
            i32 rel = i32(loopHead) - i32(b.used);
            b.emit(0x14000000u | (u32(rel) & 0x03ffffffu)); // B loopHead!
            unsigned exitAt = b.used;
            b.movImm64(rT0, fixedTarget);
            b.str64(rT0, rState, offPc);
            b.emit(0xd65f03c0u); // RET
            b.patch(ex1, 0x37f80000u | ((exitAt - ex1) << 5) | rT1);
            return;
        }

        if (!dynamicPc) b.movImm64(rT0, fixedTarget);
        // rT0 (X14) holds next guest PC.

        // Check budget <= 0 without touching NZCV!
        unsigned exit1 = b.used; b.emit(0); // TBNZ W26, #31, store_exit
        unsigned exit2 = b.used; b.emit(0); // CBZ W26, store_exit

        // The emitted hash and the C++ insertion below must agree.
        if (saveNzcv) b.emit(0xd53b4200u | rNzcv); // MRS X24, NZCV
        b.emit(0xd342fdc0u | rT1); // LSR X15, X14, #2
        b.emit(0xd340fdc0u | (jumpShift << 16) | rT2); // LSR X25, X14, #jumpShift
        b.emit(0xca1901efu);       // EOR X15, X15, X25
        b.emit(0x924001efu | ((jumpBits - 1) << 10)); // AND X15, X15, #(jumpBuckets - 1)
        b.emit(0x8b0f162fu);       // ADD X15, X17, X15, LSL #5 (32-byte FastJump)
        b.emit(0xa94071f9u);       // LDP X25, X28, [X15] (X25=pc, X28=target)
        b.emit(0xeb0e033fu);       // CMP X25, X14
        unsigned miss1 = b.used; b.emit(0); // B.NE restore_exit
        b.ldr32(rT2, rT1, 24);
        b.emit(0x6b19035fu);       // CMP W26, W25
        unsigned noCredit = b.used; b.emit(0);
        b.ldr64(rT1, rT1, 16);     // X15 = domain
        b.emit(0xeb1001ffu);       // CMP X15, X16 (domain)
        unsigned miss2 = b.used; b.emit(0); // B.NE restore_exit
        unsigned miss3 = b.used; b.emit(0); // CBZ X28, restore_exit

        // HIT! Restore NZCV and BR X28!
        if (saveNzcv) b.emit(0xd51b4200u | rNzcv);
        b.emit(0xd61f0380u); // BR X28

        unsigned restoreExit = b.used;
        if (saveNzcv) b.emit(0xd51b4200u | rNzcv);
        unsigned storeExit = b.used;
        b.str64(rT0, rState, offPc);
        b.emit(0xd65f03c0u); // RET

        b.patch(exit1, 0x37f80000u | ((storeExit - exit1) << 5) | rBudget);
        b.patch(exit2, 0x34000000u | ((storeExit - exit2) << 5) | rBudget);
        b.patch(miss1, 0x54000001u | ((restoreExit - miss1) << 5));
        b.patch(noCredit, 0x54000003u | ((restoreExit - noCredit) << 5)); // B.LO
        b.patch(miss2, 0x54000001u | ((restoreExit - miss2) << 5));
        b.patch(miss3, 0xb4000000u | ((restoreExit - miss3) << 5) | rT3);
    }

    // Only baseline register-to-register operations without FP rounding,
    // saturation, traps or status updates. No guest register number can
    // select a host register. V0..V2 are scratch across the trampoline.
    bool emitVector(Buf& b, u32 i) {
        const unsigned d = i & 31, n = (i >> 5) & 31, m = (i >> 16) & 31;
        const unsigned size = (i >> 22) & 3;
        const bool q = i & (1u << 30), u = i & (1u << 29);
        bool binary = true, accumulate = false;
        switch (i & 0x9f20fc00u) {
            case 0x0e201c00: // AND/BIC/ORR/ORN, EOR/BSL/BIT/BIF
                accumulate = u && size;
                break;
            case 0x0e208400: // ADD/SUB
            case 0x0e208c00: // CMTST/CMEQ
            case 0x0e203400: // CMGT/CMHI
            case 0x0e203c00: // CMGE/CMHS
            case 0x0e204400: // SSHL/USHL
                if (!q && size == 3) return false;
                break;
            case 0x0e209400: // MLA/MLS
                if (size == 3) return false;
                accumulate = true;
                break;
            case 0x0e209c00: // MUL, excluding polynomial multiply
                if (u || size == 3) return false;
                break;
            case 0x0e206400: // SMAX/UMAX
            case 0x0e206c00: // SMIN/UMIN
                if (size == 3) return false;
                break;
            default: {
                const u32 rev = i & 0xbf3ffc00u;
                if (!((rev == 0x0e200800 && size < 3) || // REV64
                      (rev == 0x2e200800 && size < 2) || // REV32
                      (rev == 0x0e201800 && size == 0) || // REV16
                      (i & 0xffbffc00u) == 0x1e204000)) // FMOV Sd,Sn / Dd,Dn
                    return false;
                binary = false;
            }
        }
        b.addImm64(rT1, rState, offVec);
        // Read operands before writing the destination, including aliases.
        if (accumulate) b.emit(0x3dc001e0u | (d << 10)); // LDR Q0,[X15,#d*16]
        b.emit(0x3dc001e1u | (n << 10));
        if (binary) b.emit(0x3dc001e2u | (m << 10));
        b.emit((binary ? ((i & 0xffe0fc00u) | (2u << 16)) : (i & 0xfffffc00u)) | (1u << 5));
        b.emit(0x3d8001e0u | (d << 10)); // STR Q0,[X15,#d*16], including cleared high lanes
        return true;
    }

    bool compile(Arm64& cpu, u32 codeOffset, Block& blk) {
        Buf b;
        RegCache rc{b, offX};
        const u8* pageRam = cpu.m.ram.data() + codeOffset;
        const u64 startPc = cpu.pc;
        constexpr unsigned maxInsns = 48;

        u64 curPc = startPc;
        unsigned count = 0;

        struct MissRecord {
            std::vector<unsigned> patches;
            u64 pc;
            unsigned retired;
            RegCache::Slot savedSlots[3];
        };
        std::vector<MissRecord> missStubs;

        bool terminated = false;

        b.emit(0xd503249fu); // BTI j
        unsigned loopHead = b.used;

        while (count < maxInsns && ((curPc ^ startPc) >> 12) == 0 && b.ok) {
            u32 insn = le32(pageRam + (curPc & 4095));
            unsigned d = insn & 31, n = (insn >> 5) & 31, rm = (insn >> 16) & 31, ra = (insn >> 10) & 31;
            unsigned cls = (insn >> 25) & 15;
            bool wide = insn >> 31;
            unsigned pinned = 0;
            bool handled = false;
            bool endsBlock = false;

            auto advance = [&]() {
                ++count;
                curPc += 4;
            };

            // 1. Data Processing - Immediate (cls == 8 || cls == 9)
            if (cls == 8 || cls == 9) {
                unsigned op0 = (insn >> 23) & 7;
                if (op0 <= 1) {
                    i64 imm = sext((u64((insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3), 21);
                    u64 val = wide ? ((curPc & ~4095ULL) + u64(imm << 12)) : (curPc + u64(imm));
                    unsigned hd = rc.write(d, false, pinned);
                    if (hd != rZr) b.movImm64(hd, val);
                    advance();
                    handled = true;
                } else if (op0 == 2 || op0 == 3) {
                    bool update = (insn >> 29) & 1;
                    unsigned hn = rc.read(n, true, pinned);
                    unsigned hd = rc.write(d, !update, pinned);
                    b.emit((insn & ~0x3ffu) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if (op0 == 4) {
                    unsigned opc = (insn >> 29) & 3;
                    unsigned hn = rc.read(n, false, pinned);
                    unsigned hd = rc.write(d, opc != 3, pinned);
                    b.emit((insn & ~0x3ffu) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if (op0 == 5) {
                    unsigned opc = (insn >> 29) & 3;
                    if (opc != 1) {
                        unsigned hd = rc.write(d, false, pinned, opc == 3);
                        b.emit((insn & ~31u) | hd);
                        advance();
                        handled = true;
                    }
                } else if (op0 == 6) {
                    unsigned opc = (insn >> 29) & 3;
                    if (opc <= 2) {
                        unsigned hn = rc.read(n, false, pinned);
                        unsigned hd = rc.write(d, false, pinned, opc == 1);
                        b.emit((insn & ~0x3ffu) | (hn << 5) | hd);
                        advance();
                        handled = true;
                    }
                } else if (op0 == 7 && ((insn >> 21) & 1) == 0) {
                    unsigned hn = rc.read(n, false, pinned);
                    unsigned hm = rc.read(rm, false, pinned);
                    unsigned hd = rc.write(d, false, pinned);
                    b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                    advance();
                    handled = true;
                }
            }
            // 2. Data Processing - Register (cls == 5 || cls == 13)
            else if (cls == 5 || cls == 13) {
                if ((insn & 0x1f000000u) == 0x0a000000u) {
                    unsigned hn = rc.read(n, false, pinned);
                    unsigned hm = rc.read(rm, false, pinned);
                    unsigned hd = rc.write(d, false, pinned);
                    b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if ((insn & 0x1f200000u) == 0x0b000000u) {
                    unsigned hn = rc.read(n, false, pinned);
                    unsigned hm = rc.read(rm, false, pinned);
                    unsigned hd = rc.write(d, false, pinned);
                    b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if ((insn & 0x1f200000u) == 0x0b200000u) {
                    bool update = (insn >> 29) & 1;
                    unsigned hn = rc.read(n, true, pinned);
                    unsigned hm = rc.read(rm, false, pinned);
                    unsigned hd = rc.write(d, !update, pinned);
                    b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if ((insn & 0x1fe0fc00u) == 0x1a000000u) {
                    unsigned hn = rc.read(n, false, pinned);
                    unsigned hm = rc.read(rm, false, pinned);
                    unsigned hd = rc.write(d, false, pinned);
                    b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if ((insn & 0x3fe00410u) == 0x3a400000u) {
                    bool isImm = (insn >> 11) & 1;
                    unsigned hn = rc.read(n, false, pinned);
                    if (isImm) {
                        b.emit((insn & ~(31u << 5)) | (hn << 5));
                    } else {
                        unsigned hm = rc.read(rm, false, pinned);
                        b.emit((insn & ~((31u << 16) | (31u << 5))) | (hm << 16) | (hn << 5));
                    }
                    advance();
                    handled = true;
                } else if ((insn & 0x1fe00800u) == 0x1a800000u) {
                    unsigned hn = rc.read(n, false, pinned);
                    unsigned hm = rc.read(rm, false, pinned);
                    unsigned hd = rc.write(d, false, pinned);
                    b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                    advance();
                    handled = true;
                } else if ((insn & 0x1fe00000u) == 0x1ac00000u) {
                    bool oneSrc = (insn >> 30) & 1;
                    unsigned op2 = (insn >> 10) & 63;
                    if (oneSrc) {
                        if (rm == 0 && op2 <= 5) {
                            unsigned hn = rc.read(n, false, pinned);
                            unsigned hd = rc.write(d, false, pinned);
                            b.emit((insn & ~0x3ffu) | (hn << 5) | hd);
                            advance();
                            handled = true;
                        }
                    } else if (op2 == 2 || op2 == 3 || (op2 >= 8 && op2 <= 11)) {
                        unsigned hn = rc.read(n, false, pinned);
                        unsigned hm = rc.read(rm, false, pinned);
                        unsigned hd = rc.write(d, false, pinned);
                        b.emit((insn & ~((31u << 16) | 0x3ffu)) | (hm << 16) | (hn << 5) | hd);
                        advance();
                        handled = true;
                    }
                } else if ((insn & 0x1f000000u) == 0x1b000000u) {
                    unsigned op31 = (insn >> 21) & 7;
                    if (op31 == 0 || op31 == 1 || op31 == 2 || op31 == 5 || op31 == 6) {
                        unsigned hn = rc.read(n, false, pinned);
                        unsigned hm = rc.read(rm, false, pinned);
                        unsigned ha = (op31 == 2 || op31 == 6) ? rZr : rc.read(ra, false, pinned);
                        b.emit((insn & ~((31u << 16) | (31u << 10) | 0x3ffu)) |
                               (hm << 16) | (ha << 10) | (hn << 5) | rT0);
                        pinned = 0;
                        unsigned hd = rc.write(d, false, pinned);
                        if (hd != rZr) b.emit(0xaa0003e0u | (rT0 << 16) | hd);
                        advance();
                        handled = true;
                    }
                }
            }
            else if (cls == 7 || cls == 15) {
                if (emitVector(b, insn)) {
                    advance();
                    handled = true;
                }
            }
            // 3. Loads and Stores (scalar integer + SIMD/FP)
            else if ((cls & 5) == 4) {
                bool isSimd = (insn >> 26) & 1;
                if (!isSimd && (insn & 0x3b000000u) == 0x18000000u) {
                    // PC-relative Literal LDR (Wt, Xt, LDRSW)
                    unsigned scale = insn >> 30;
                    if (scale <= 2) {
                        unsigned bytes = (scale == 1) ? 8u : 4u;
                        u64 va = curPc + u64(sext(insn >> 5, 19) * 4);
                        b.movImm64(rT0, va);
                        MissRecord mr;
                        mr.pc = curPc;
                        mr.retired = count;
                        std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                        emitMmuCheck(b, false, bytes, mr.patches);
                        unsigned ht = rc.write(d, false, pinned);
                        // scale 0 -> LDR Wt (0xb9400000), 1 -> LDR Xt (0xf9400000), 2 -> LDRSW Xt (0xb9800000)
                        u32 op = scale == 0 ? 0xb9400000u : scale == 1 ? 0xf9400000u : 0xb9800000u;
                        b.emit(op | (rT0 << 5) | ht);
                        missStubs.push_back(std::move(mr));
                        advance();
                        handled = true;
                    }
                } else if (!isSimd && (insn & 0x3b000000u) == 0x39000000u) {
                    // Unsigned offset LDR/STR
                    unsigned scale = insn >> 30;
                    unsigned opc = (insn >> 22) & 3;
                    unsigned bytes = 1u << scale;
                    bool isWrite = (opc == 0);
                    if (!(scale == 3 && opc >= 2)) {
                        u32 imm = ((insn >> 10) & 4095u) << scale;
                        unsigned hn = rc.read(n, true, pinned);
                        if (imm == 0) b.emit(0xaa0003eeu | (hn << 16));
                        else if (imm < 4096) b.addImm64(rT0, hn, imm);
                        else { b.movImm64(rT1, imm); b.emit(0x8b0f000eu | (hn << 5)); }

                        MissRecord mr;
                        mr.pc = curPc;
                        mr.retired = count;
                        std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                        emitMmuCheck(b, isWrite, bytes, mr.patches);

                        u32 memOp = (insn & 0xffc00000u) | (rT0 << 5);
                        if (isWrite) {
                            unsigned ht = rc.read(d, false, pinned);
                            b.emit(memOp | ht);
                        } else {
                            unsigned ht = rc.write(d, false, pinned);
                            b.emit(memOp | ht);
                        }
                        missStubs.push_back(std::move(mr));
                        advance();
                        handled = true;
                    }
                } else if (!isSimd && (insn & 0x3b200000u) == 0x38000000u) {
                    // Unscaled (LDUR/STUR), Post-index, Pre-index LDR/STR
                    unsigned mode = (insn >> 10) & 3; // 0=unscaled, 1=post, 3=pre
                    unsigned scale = insn >> 30;
                    unsigned opc = (insn >> 22) & 3;
                    unsigned bytes = 1u << scale;
                    bool isWrite = (opc == 0);
                    bool wb = (mode == 1 || mode == 3);
                    if (mode != 2 && !(scale == 3 && opc >= 2) && (!wb || isWrite || n != d)) {
                        i64 imm9 = sext((insn >> 12) & 511u, 9);
                        i64 effOff = (mode == 1) ? 0 : imm9;
                        unsigned hn = rc.read(n, true, pinned);
                        if (effOff == 0) b.emit(0xaa0003eeu | (hn << 16));
                        else if (effOff > 0) b.addImm64(rT0, hn, u32(effOff));
                        else b.subImm64(rT0, hn, u32(-effOff));

                        MissRecord mr;
                        mr.pc = curPc;
                        mr.retired = count;
                        std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                        emitMmuCheck(b, isWrite, bytes, mr.patches);

                        // Convert to unsigned-offset [X14, #0]
                        u32 memOp = (insn & 0xffc00000u) | 0x01000000u | (rT0 << 5);
                        if (isWrite) {
                            unsigned ht = rc.read(d, false, pinned);
                            b.emit(memOp | ht);
                        } else {
                            unsigned ht = rc.write(d, false, pinned);
                            b.emit(memOp | ht);
                        }
                        if (wb && imm9 != 0) {
                            unsigned hnw = rc.write(n, true, pinned, true);
                            if (imm9 > 0) b.addImm64(hnw, hnw, u32(imm9));
                            else b.subImm64(hnw, hnw, u32(-imm9));
                        }
                        missStubs.push_back(std::move(mr));
                        advance();
                        handled = true;
                    }
                } else if (!isSimd && (insn & 0x3b200c00u) == 0x38200800u) {
                    // Register-offset LDR/STR: [Xn, Rm, <ext> #<S ? scale : 0>]
                    unsigned scale = insn >> 30;
                    unsigned opc = (insn >> 22) & 3;
                    unsigned ext = (insn >> 13) & 7;
                    unsigned sbit = (insn >> 12) & 1;
                    unsigned bytes = 1u << scale;
                    bool isWrite = (opc == 0);
                    if (!(scale == 3 && opc >= 2) && (ext == 2 || ext == 3 || ext == 6 || ext == 7)) {
                        unsigned hn = rc.read(n, true, pinned);
                        unsigned hm = rc.read(rm, false, pinned);
                        unsigned sh = sbit ? scale : 0;
                        // ADD X14, Xn, Rm, <ext> #sh
                        b.emit(0x8b200000u | (hm << 16) | (ext << 13) | (sh << 10) | (hn << 5) | rT0);

                        MissRecord mr;
                        mr.pc = curPc;
                        mr.retired = count;
                        std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                        emitMmuCheck(b, isWrite, bytes, mr.patches);

                        u32 memOp = (insn & 0xffc00000u) | 0x01000000u | (rT0 << 5);
                        if (isWrite) {
                            unsigned ht = rc.read(d, false, pinned);
                            b.emit(memOp | ht);
                        } else {
                            unsigned ht = rc.write(d, false, pinned);
                            b.emit(memOp | ht);
                        }
                        missStubs.push_back(std::move(mr));
                        advance();
                        handled = true;
                    }
                } else if (!isSimd && (insn & 0x3a000000u) == 0x28000000u) {
                    // Scalar LDP / STP
                    unsigned opc = insn >> 30;
                    unsigned type = (insn >> 23) & 3;
                    bool isLoad = (insn >> 22) & 1;
                    if (type >= 1 && opc != 3 && !(opc == 1 && !isLoad)) {
                        unsigned elemSize = (opc == 2) ? 8u : 4u;
                        i64 imm = sext((insn >> 15) & 127u, 7) * i64(elemSize);
                        unsigned rt2 = (insn >> 10) & 31;
                        bool wb = (type == 1 || type == 3);
                        if (!wb || !isLoad || (n != d && n != rt2)) {
                            unsigned hn = rc.read(n, true, pinned);
                            i64 effOff = (type == 1) ? 0 : imm;
                            if (effOff == 0) b.emit(0xaa0003eeu | (hn << 16));
                            else if (effOff > 0 && effOff < 4096) b.addImm64(rT0, hn, u32(effOff));
                            else if (effOff < 0 && -effOff < 4096) b.subImm64(rT0, hn, u32(-effOff));
                            else { b.movImm64(rT1, u64(effOff)); b.emit(0x8b0f000eu | (hn << 5)); }

                            MissRecord mr;
                            mr.pc = curPc;
                            mr.retired = count;
                            std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                            emitMmuCheck(b, !isLoad, elemSize * 2, mr.patches);

                            u32 pairOp = (insn & 0xc0400000u) | 0x29000000u | (rT0 << 5);
                            if (isLoad) {
                                unsigned ht1 = rc.write(d, false, pinned);
                                unsigned ht2 = rc.write(rt2, false, pinned);
                                b.emit(pairOp | (ht2 << 10) | ht1);
                            } else {
                                unsigned ht1 = rc.read(d, false, pinned);
                                unsigned ht2 = rc.read(rt2, false, pinned);
                                b.emit(pairOp | (ht2 << 10) | ht1);
                            }
                            if (wb) {
                                unsigned hnw = rc.write(n, true, pinned, true);
                                if (imm > 0 && imm < 4096) b.addImm64(hnw, hnw, u32(imm));
                                else if (imm < 0 && -imm < 4096) b.subImm64(hnw, hnw, u32(-imm));
                                else if (imm != 0) { b.movImm64(rT1, u64(imm)); b.emit(0x8b0f0000u | (hnw << 5) | hnw); }
                            }
                            missStubs.push_back(std::move(mr));
                            advance();
                            handled = true;
                        }
                    }
                } else if (isSimd && (insn & 0x3a000000u) == 0x28000000u) {
                    // SIMD 128-bit LDP Q / STP Q (critical for memcpy/memset!)
                    unsigned opc = insn >> 30;
                    unsigned type = (insn >> 23) & 3;
                    bool isLoad = (insn >> 22) & 1;
                    if (opc == 2 && type >= 1) { // 128-bit Q pair (32 bytes)
                        i64 imm = sext((insn >> 15) & 127u, 7) * 16;
                        unsigned rt2 = (insn >> 10) & 31;
                        bool wb = (type == 1 || type == 3);
                        unsigned hn = rc.read(n, true, pinned);
                        i64 effOff = (type == 1) ? 0 : imm;
                        if (effOff == 0) b.emit(0xaa0003eeu | (hn << 16));
                        else if (effOff > 0 && effOff < 4096) b.addImm64(rT0, hn, u32(effOff));
                        else if (effOff < 0 && -effOff < 4096) b.subImm64(rT0, hn, u32(-effOff));
                        else { b.movImm64(rT1, u64(effOff)); b.emit(0x8b0f000eu | (hn << 5)); }

                        MissRecord mr;
                        mr.pc = curPc;
                        mr.retired = count;
                        std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                        emitMmuCheck(b, !isLoad, 32, mr.patches);

                        if (isLoad) {
                            b.emit(0xad4005c0u); // LDP Q0, Q1, [X14, #0]
                            b.addImm64(rT1, rState, offVec + d * 16);
                            b.emit(0x3d8001e0u); // STR Q0, [X15, #0]
                            b.addImm64(rT1, rState, offVec + rt2 * 16);
                            b.emit(0x3d8001e1u); // STR Q1, [X15, #0]
                        } else {
                            b.addImm64(rT1, rState, offVec + d * 16);
                            b.emit(0x3dc001e0u); // LDR Q0, [X15, #0]
                            b.addImm64(rT1, rState, offVec + rt2 * 16);
                            b.emit(0x3dc001e1u); // LDR Q1, [X15, #0]
                            b.emit(0xad0005c0u); // STP Q0, Q1, [X14, #0]
                        }
                        if (wb) {
                            unsigned hnw = rc.write(n, true, pinned, true);
                            if (imm > 0 && imm < 4096) b.addImm64(hnw, hnw, u32(imm));
                            else if (imm < 0 && -imm < 4096) b.subImm64(hnw, hnw, u32(-imm));
                            else if (imm != 0) { b.movImm64(rT1, u64(imm)); b.emit(0x8b0f0000u | (hnw << 5) | hnw); }
                        }
                        missStubs.push_back(std::move(mr));
                        advance();
                        handled = true;
                    }
                } else if (isSimd && (insn & 0x3b000000u) == 0x39000000u) {
                    // Unsigned-offset LDR/STR B,H,S,D,Q. Scalar loads clear
                    // every upper lane, scalar stores touch only their width.
                    unsigned scale = insn >> 30;
                    unsigned opc = (insn >> 22) & 3;
                    if (opc < 2 || scale == 0) {
                        bool isLoad = opc & 1;
                        unsigned shift = opc >= 2 ? 4 : scale;
                        u32 imm = ((insn >> 10) & 4095u) << shift;
                        unsigned hn = rc.read(n, true, pinned);
                        if (imm == 0) b.emit(0xaa0003eeu | (hn << 16));
                        else if (imm < 4096) b.addImm64(rT0, hn, imm);
                        else { b.movImm64(rT1, imm); b.emit(0x8b0f000eu | (hn << 5)); }

                        MissRecord mr;
                        mr.pc = curPc;
                        mr.retired = count;
                        std::memcpy(mr.savedSlots, rc.slots.data(), sizeof(mr.savedSlots));
                        emitMmuCheck(b, !isLoad, 1u << shift, mr.patches);

                        b.addImm64(rT1, rState, offVec + d * 16);
                        const u32 move = (insn & 0xffc00000u) | (rT0 << 5);
                        if (isLoad) {
                            b.emit(move); // LDR B0/H0/S0/D0/Q0, [X14]
                            b.emit(0x3d8001e0u); // STR Q0, [X15, #0]
                        } else {
                            b.emit(0x3dc001e0u); // LDR Q0, [X15, #0]
                            b.emit(move); // STR B0/H0/S0/D0/Q0, [X14]
                        }
                        missStubs.push_back(std::move(mr));
                        advance();
                        handled = true;
                    }
                }
            }
            // 4. Branches & NOP (cls == 10 || cls == 11)
            else if (cls == 10 || cls == 11) {
                if (insn == 0xd503201fu) {
                    advance();
                    handled = true;
                } else if ((insn & 0x7c000000u) == 0x14000000u) {
                    i64 off = sext(insn, 26) * 4;
                    u64 target = curPc + u64(off);
                    if (wide) b.movImm64(rLr, curPc + 4);
                    advance();
                    rc.clearAll();
                    emitExitOrChain(b, count, target, false, startPc, loopHead, true);
                    handled = true;
                    endsBlock = true;
                    terminated = true;
                } else if ((insn & 0xff000010u) == 0x54000000u) {
                    unsigned cc = insn & 15;
                    i64 off = sext(insn >> 5, 19) * 4;
                    u64 taken = curPc + u64(off);
                    u64 fall = curPc + 4;
                    advance();
                    rc.clearAll();
                    unsigned notTaken = b.used;
                    b.emit(0);
                    emitExitOrChain(b, count, taken, false, startPc, loopHead, true);
                    unsigned fallAt = b.used;
                    b.patch(notTaken, 0x54000000u | ((fallAt - notTaken) << 5) | (cc ^ 1));
                    emitExitOrChain(b, count, fall, false, startPc, loopHead, true);
                    handled = true;
                    endsBlock = true;
                    terminated = true;
                } else if ((insn & 0x7e000000u) == 0x34000000u) {
                    bool nz = (insn >> 24) & 1;
                    i64 off = sext(insn >> 5, 19) * 4;
                    u64 taken = curPc + u64(off);
                    u64 fall = curPc + 4;
                    unsigned ht = rc.read(d, false, pinned);
                    b.emit((wide ? 0xaa0003e0u : 0x2a0003e0u) | (ht << 16) | rT2);
                    advance();
                    rc.clearAll();
                    unsigned notTaken = b.used;
                    b.emit(0);
                    emitExitOrChain(b, count, taken, false, startPc, loopHead, true);
                    unsigned fallAt = b.used;
                    b.patch(notTaken, (wide ? 0xb4000000u : 0x34000000u) | (u32(!nz) << 24) |
                                      ((fallAt - notTaken) << 5) | rT2);
                    emitExitOrChain(b, count, fall, false, startPc, loopHead, true);
                    handled = true;
                    endsBlock = true;
                    terminated = true;
                } else if ((insn & 0x7e000000u) == 0x36000000u) {
                    bool nz = (insn >> 24) & 1;
                    unsigned bit = (wide ? 32u : 0u) | ((insn >> 19) & 31u);
                    i64 off = sext(insn >> 5, 14) * 4;
                    u64 taken = curPc + u64(off);
                    u64 fall = curPc + 4;
                    unsigned ht = rc.read(d, false, pinned);
                    b.emit(0xaa0003e0u | (ht << 16) | rT2);
                    advance();
                    rc.clearAll();
                    unsigned notTaken = b.used;
                    b.emit(0);
                    emitExitOrChain(b, count, taken, false, startPc, loopHead, true);
                    unsigned fallAt = b.used;
                    b.patch(notTaken, ((bit >> 5) << 31) | 0x36000000u | (u32(!nz) << 24) |
                                      ((bit & 31u) << 19) | ((fallAt - notTaken) << 5) | rT2);
                    emitExitOrChain(b, count, fall, false, startPc, loopHead, true);
                    handled = true;
                    endsBlock = true;
                    terminated = true;
                } else if ((insn & 0xff9ffc1fu) == 0xd61f0000u) {
                    unsigned op = (insn >> 21) & 3;
                    if (op <= 2) {
                        unsigned hn = rc.read(n, false, pinned);
                        b.emit(0xaa0003eeu | (hn << 16)); // MOV X14, hn
                        if (op == 1) b.movImm64(rLr, curPc + 4);
                        advance();
                        rc.clearAll();
                        emitExitOrChain(b, count, 0, true, startPc, loopHead, true);
                        handled = true;
                        endsBlock = true;
                        terminated = true;
                    }
                }
            }

            if (!handled || endsBlock) break;
        }

        if (count == 0 || !b.ok) return false;

        if (!terminated) {
            rc.clearAll();
            emitExitOrChain(b, count, curPc, false, startPc, loopHead, true);
        }

        // Emit precise MMU/SMC miss exit stubs
        for (auto& mr : missStubs) {
            unsigned stubAt = b.used;
            b.emit(0xd51b4200u | rNzcv);
            for (int i = 0; i < 3; ++i) {
                if (!mr.savedSlots[i].dirty || mr.savedSlots[i].guest < 0) continue;
                b.str64(unsigned(11 + i), rState, offX + unsigned(mr.savedSlots[i].guest) * 8);
            }
            if (mr.retired) {
                b.addImm32(rRetired, rRetired, mr.retired);
                b.subImm32(rBudget, rBudget, mr.retired);
            }
            b.movImm64(rT0, mr.pc);
            b.str64(rT0, rState, offPc);
            b.emit(0xd65f03c0u); // RET

            for (unsigned at : mr.patches) {
                u32 prev = b.code[at - 1];
                u32 condOp = 0x54000001u; // B.NE
                if ((prev & 0xff00001fu) == 0xf100001fu) condOp = 0x54000008u; // B.HI (page cross)
                b.patch(at, condOp | ((stubAt - at) << 5));
            }
        }

        if (!b.ok) return false;

        // Keep the exact source next to the immutable block. It expires
        // with the same arena unit and is never executed.
        if (b.used + count > b.code.size()) return false;
        blk.sourceOffset = u16(b.used * 4);
        const u8* source = pageRam + (startPc & 4095);
        for (unsigned k=0; k<count; ++k) b.emit(le32(source + k * 4));
        u64 before = arena.retirement();
        u64 at = arena.publish(reinterpret_cast<const u8*>(b.code.data()), b.used * 4);
        if (arena.retirement() != before) ++domain;
        if (at == UINT64_MAX) return false;

        blk.pc = startPc;
        blk.code = at;
        blk.physPage = codeOffset;
        blk.firstWord = le32(pageRam + (startPc & 4095));
        blk.count = u16(count);
        blk.user = u8(!(cpu.ps & 4));
        blk.spSel = u8(cpu.ps & 1);
        blk.state = 1;
        return true;
    }

  public:
    Arm64Jit(unsigned xOff, unsigned spOff, unsigned pcOff, unsigned psOff, unsigned vecOff)
        : arena(false), trampArena(false), offX(xOff), offSp(spOff), offPc(pcOff), offPs(psOff), offVec(vecOff) {
        buildTrampoline();
    }

    void invalidate() { ++domain; }

    unsigned run(Arm64& cpu, u32 codeOffset, unsigned budget) {
        if (!trampoline || budget < 2) return 0;
        const u64 pc = cpu.pc;
        if (pendingWords) {
            if (pc == pendingPc) {
                --pendingWords;
                pendingPc += 4;
                return 0;
            }
            pendingWords = 0;
        }
        const u8 user = u8(!(cpu.ps & 4));
        const u8 spSel = u8(cpu.ps & 1);
        const u32 idx = u32((pc >> 2) ^ (pc >> (tableBits + 2))) & (tableSize - 1);
        auto& blk = blocks[idx];

        const u8* pageRam = cpu.m.ram.data() + codeOffset;
        const auto* source = pageRam + (pc & 4095);
        const u32 word0 = u32(cpu.readRam(codeOffset + (pc & 4095), 4));
        auto& owner = cpu.lead();
        auto& watch = owner.watched[codeOffset >> 12];
        if (!(watch & Arm64::codeWatch)) {
            if (blk.pc != pc || blk.firstWord != word0) {
                blk = {};
                blk.pc = pc;
                blk.firstWord = word0;
            }
            if (blk.state == 2 || (blk.state == 0 && ++blk.heat < 16)) return 0;
            {
                auto guard = cpu.lockDevice();
                watch |= Arm64::codeWatch;
            }
            // A writer may have won the handoff back to shared execution.
            if (!(watch & Arm64::codeWatch) || le32(source) != word0) return 0;
        }
        const unsigned mode = (user << 1) | spSel;
        if (sourceStamp != owner.codeStamp) {
            invalidate();
            sourceStamp = owner.codeStamp;
        }
        // Pack several blocks into one protection unit. A second visit to
        // any pending entry seals the current batch before source checks,
        // execution or publishing a chain. Never execute a writable page.
        if (blk.state == 1 && blk.pc == pc && !arena.expired(blk.code) &&
            !arena.ready(blk.code) && !arena.seal()) return 0;
        if (blk.state == 1 && blk.pc == pc && arena.ready(blk.code) &&
            std::memcmp(source, arena.entry(blk.code) + blk.sourceOffset, blk.count * 4)) {
            invalidate();
            blk = {};
        }

        if (blk.state != 1 || blk.pc != pc || blk.physPage != codeOffset ||
            blk.user != user || blk.spSel != spSel || blk.firstWord != word0 ||
            !arena.ready(blk.code)) {
            if (blk.state == 2 && blk.pc == pc && blk.firstWord == word0) return 0;
            if (blk.pc != pc || blk.firstWord != word0) {
                blk = {};
                blk.pc = pc;
                blk.firstWord = word0;
                blk.physPage = codeOffset;
                blk.user = user;
                blk.spSel = spSel;
            }
            if (blk.heat < 16 && ++blk.heat < 16) return 0;
            if (!compile(cpu, codeOffset, blk)) {
                blk.state = 2;
                return 0;
            }
            pendingPc = pc + 4;
            pendingWords = blk.count - 1;
            return 0;
        }

        if (blk.count > budget) return 0;
        const u64 modeDomain = (domain << 2) | mode;
        const u8* entry = arena.entry(blk.code);
        u32 jIdx = u32((pc >> 2) ^ (pc >> jumpShift)) & (jumpBuckets - 1);
        jumpTable[jIdx] = {pc, entry, modeDomain, blk.count};

        Arm64Env env{
            cpu.fast[Arm64::Read],
            cpu.fast[Arm64::Write],
            jumpTable.data(),
            cpu.m.ram.data(),
            owner.watched.data(),
            cpu.fastStamp | u64(user),
            spSel,
            budget
        };

        using Fn = u64 (*)(Arm64*, Arm64Env*, const u8*, u64);
        return unsigned(reinterpret_cast<Fn>(const_cast<u8*>(trampoline))(&cpu, &env, entry, modeDomain));
    }
};

#else
class Arm64Jit {
  public:
    Arm64Jit(unsigned, unsigned, unsigned, unsigned, unsigned) {}
    void invalidate() {}
    unsigned run(Arm64&, u32, unsigned) { return 0; }
};
#endif

void Arm64::invalidateJit() {
    if (jit) jit->invalidate();
}

void Arm64::JitDeleter::operator()(Arm64Jit* p) const { delete p; }

unsigned Arm64::runJit(u32 codeOffset, unsigned budget) {
    if (!m.translateBlocks || trace) return 0;
    if (!jit) {
        const auto* base = reinterpret_cast<const char*>(this);
        jit.reset(new Arm64Jit(
            unsigned(reinterpret_cast<const char*>(&x) - base),
            unsigned(reinterpret_cast<const char*>(&sp) - base),
            unsigned(reinterpret_cast<const char*>(&pc) - base),
            unsigned(reinterpret_cast<const char*>(&ps) - base),
            unsigned(reinterpret_cast<const char*>(&vec) - base)));
    }
    return jit->run(*this, codeOffset, budget);
}

Arm64::Arm64(Machine& host, unsigned id, Arm64* lead)
    : m(host), coreId(id), primary(lead), isOnline(id == 0),
      watched(lead ? 0 : (host.ram.size() >> 12)) {}
Arm64::~Arm64() = default;

} // namespace layer

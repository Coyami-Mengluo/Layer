#pragma once
#include "media.h"
#include "native.h"
#include "profile.h"
#include <array>
#include <atomic>
#include <bit>
#include <cstring>

namespace layer {
class Machine;
class CpuCluster;

// x86 exception vector and optional error code, shared by both execution modes.
struct Fault {
    int number;
    int code = -1;
};

using i128 = __int128;
using u128 = unsigned __int128;

class LongCpu : private Registers {
    friend class Arm64; // same little-endian, atomic guest RAM helpers
    friend class Translator;
    friend class BlockCache;
    friend class Checkpoint;
    friend class CpuCluster;
    friend class Machine;
    friend struct DecodeTest;
    friend struct TranslationTest;
    friend struct SseOperation;
    Machine& bus;
    CpuCluster* group = nullptr;
    unsigned core = 0;
    bool asleep = false;
    u64 currentTick = 0, retired = 0;
    unsigned completed = 0;
    int delivery = -1;
    LongCpu(Machine& bus, unsigned id, CpuCluster* group, u32 mask);
    u64 clock() const;
    void slice(unsigned budget);
    void fault(int number, int code, u64 savedFlags, u64 savedSp);
    void fail(const std::string& reason);
    std::atomic<u32>* gate = nullptr;
#ifdef LAYER_PROFILE
    profile::Lane samples;
#endif
#ifdef LAYER_CPU_PROFILE
    profile::CpuMeter* meter=nullptr;
#endif
    bool reserved = false;
    void reserve();
    void release();
    void checkpoint();
    void serialize() { if (gate && !reserved) reserve(); }
    // Keep the fetch of the first eight instruction bytes in the hot loop.
    // A split fetch only reads the second word if needed, never past RAM.
    static u64 sharedRead(const u8* p,int n){
        uintptr_t a=reinterpret_cast<uintptr_t>(p);
        auto* word=reinterpret_cast<const u64*>(a & ~uintptr_t(7));
        unsigned shift=unsigned(a&7)*8;
        u64 value=__atomic_load_n(word,__ATOMIC_ACQUIRE)>>shift;
        if(shift+8*n>64)
            value|=__atomic_load_n(word+1,__ATOMIC_ACQUIRE)<<(64-shift);
        return value&mask(n);
    }
    static void sharedWrite(u8* p, int n, u64 value);
    u32 userTickMask;
    u32 tickMask = 0;
    std::unique_ptr<BlockCache> blocks;
    bool entering=true,unavailable=false;
    std::array<FastPage,fastPages*2> fast{};
    unsigned stamp=2;
    // A lossy queue of physical page hints. A missed hint just keeps the
    // source-checked dispatch path for one more round.
    std::array<u32,64> pendingCode{};
    unsigned pendingCount=0;
    void invalidateFast();
    void beforeWrite(u32 physical);
    void enableTranslation();
    unsigned accelerate(unsigned budget);
    u8* ramPage(u64 addr,bool writing);
    u64 kgs = 0, gdtr = 0, idtr = 0, tss = 0, ldt = 0;
    u16 cs = 16, ss = 24, ds = 24, es = 24, fsSel = 0, gsSel = 0, tr = 0, ldtr = 0, gdtrLimit = 31,
        idtrLimit = 0;
    u64 cr0 = 0x80000011, cr2 = 0, cr3 = 0x1000, cr4 = 32, dr[8]{};
    u64 efer = 0x500, star = 0, lstar = 0, cstar = 0, sysmask = 0, pat = 0x0007040600070406ULL,
        tscBias = 0;
    u64 sysCS = 0, sysEip = 0, sysEsp = 0, tscAux = 0;
    u16 fcw = 0x37f, fsw = 0;
    std::array<double, 8> fp{};
    u8 tags = 0;
    u32 mxcsr = 0x1f80;
    Xmm ymmHigh[16]{};
    u64 xcr0=1;
    bool wideVectors() const;
    Xmm mm[8]{};
    bool mmActive = false;
    int inhibit = 0;
    u64 previousFault = 0, previousPage = 0, previousRoot = 0;
    int previousVector = -1;
    unsigned repeats = 0;

    struct Page {
        u64 tag = ~0ULL;
        u32 base = 0, epoch = 0;
    };

    u32 epoch = 1;
    std::array<Page, 4096> tlb;
    std::array<Page, 1024> execTlb;
    Page& pageSlot(u64 tag) {
        // Mix the access type into the page number so data, code and stack
        // accesses do not all contend for the same translation slot.
        return tlb[((tag >> 3) ^ (tag >> 15) ^ ((tag & 7) * 607)) & 4095];
    }
    Page& execSlot(u64 tag) {
        return execTlb[((tag >> 3) ^ (tag >> 13) ^ ((tag & 7) * 131)) & 1023];
    }
    bool selectCodePage();

    struct Pref {
        int segment = 0;
        bool opsize = false, addr = false, locked = false;
        int rep = 0, rex = 0;

        int size() const { return rex & 8 ? 8 : opsize ? 2 : 4; }

        int R() const { return (rex & 4) << 1; }

        int X() const { return (rex & 2) << 2; }

        int B() const { return (rex & 1) << 3; }

        int reg(u8 m) const { return ((m >> 3) & 7) | R(); }
#ifdef LAYER_CPU_PROFILE
        unsigned pp() const {return rep==0xf3?2:rep==0xf2?3:opsize?1:0;}
#endif
    };

    struct Arg {
        int k;
        u64 addr;
    };

    bool rex = false, compat32 = false;
    void farCode(u16 selector);

    static u64 mask(int n) { return n == 8 ? ~0ULL : (1ULL << (n * 8)) - 1; }

    static u64 high(int n) { return 1ULL << (n * 8 - 1); }

    static i64 sx(u64 x, int n) { return n == 1 ? i8(x) : n == 2 ? i16(x) : n == 4 ? i32(x) : i64(x); }

    u64 reg(int i, int n) const {
        if (n == 1 && !rex && i >= 4 && i < 8)
            return (q[i - 4] >> 8) & 255;
        return q[i] & mask(n);
    }

    void putreg(int i, int n, u64 v) {
        if (n == 1 && !rex && i >= 4 && i < 8)
            q[i - 4] = (q[i - 4] & ~0xff00ULL) | ((v & 255) << 8);
        else if (n >= 4)
            q[i] = v & mask(n);
        else
            q[i] = (q[i] & ~mask(n)) | (v & mask(n));
    }

    void reset();
    u32 walk(u64 addr, bool write, bool user, bool exec);
    u32 translate(u64 addr, bool write, bool sys = false, bool exec = false);
    u64 mem(u64 address, int bytes, bool sys = false, bool exec = false);
    void store(u64 address, int bytes, u64 value, bool sys = false);
    u64 loadPhysical(u32 addr, int n);
    void storePhysical(u32 addr, int n, u64 v);

    // Remember a translated code page rather than decoded instructions.
    // Guest writes stay visible and an execute fault on either side of a
    // page boundary leaves IP unchanged.
    u64 codeTag = ~0ULL;
    u64 fetchSlow(int n, u64 tag);

    u64 fetch(int n) {
        const u64 tag = (ip & ~4095ULL) | (cs & 3);
        const unsigned offset = ip & 4095;
        if (tag != codeTag || offset + n > 4096)
            return fetchSlow(n, tag);
        auto p = code + offset;
        u64 v = gate ? sharedRead(p,n) : n == 1 ? *p : n == 2 ? le16(p) : n == 4 ? le32(p) : le64(p);
        ip += n;
        return v;
    }

    u8 byte() { return u8(fetch(1)); }

    u64 imm(int n) { return n == 8 ? u64(i32(fetch(4))) : fetch(n); }

    void push(u64 v, int n = 8) {
        store(q[4] - n, n, v);
        q[4] -= n;
    }

    u64 pop(int n = 8) {
        u64 v = mem(q[4], n);
        q[4] += n;
        return v;
    }

    u64 base(const Pref& p) const { return p.segment == 0x64 ? fs : p.segment == 0x65 ? gs : 0; }

    u64 linear(u64 addr) const { return compat32 ? u32(addr) : addr; }

    Arg decode(u8 m, const Pref& p, int extra = 0, bool lea = false);

    u64 read(Arg a, int n) { return a.k >= 0 ? reg(a.k, n) : mem(a.addr, n); }

    void write(Arg a, int n, u64 v) {
        if (a.k >= 0)
            putreg(a.k, n, v);
        else
            store(a.addr, n, v);
    }

    // The callback can update arithmetic flags, but must not touch memory
    // or registers. Only the successful attempt gets to retire its flags.
    template<class Update> u64 lockedUpdate(Arg operand, int n, Update update) {
        if (operand.k >= 0)
            throw Fault{6};
        const unsigned shift = unsigned(operand.addr & 7) * 8;
        if (gate && !reserved && (cr0 & 0x80000000) && shift + n * 8 <= 64) {
            // Validate write access even if CMPXCHG ultimately compares
            // unequal. The guest can map devices at ordinary addresses.
            if (u8* p = ramPage(operand.addr, true)) {
                auto* word = reinterpret_cast<u64*>(p - shift / 8);
                const u64 bits = mask(n) << shift;
                const u64 saved = flags;
                u64 old = __atomic_load_n(word, __ATOMIC_ACQUIRE);
                for (;;) {
                    u64 value = (old & bits) >> shift;
                    u64 next = (old & ~bits) | ((update(value) << shift) & bits);
                    if (__atomic_compare_exchange_n(word, &old, next, false, __ATOMIC_SEQ_CST,
                                                    __ATOMIC_ACQUIRE))
                        return value;
                    flags = saved;
                }
            }
        }
        // Single CPU, MMIO, or a split access. Device transfers use the
        // same bus reservation so they cannot observe a partial update.
        serialize();
        u64 value = read(operand, n);
        write(operand, n, update(value));
        return value;
    }

    void flag(u64 bit, bool set) {
        if (set)
            flags |= bit;
        else
            flags &= ~bit;
    }

    void szp(u64 v, int n);
    u64 alu(int op, u64 a, u64 b, int n);
    u64 shift(int op, u64 a, unsigned count, int n);
    bool test(int cc) const;
    void product(u64 b, int n, bool sign);
    u64 imul(u64 a, u64 b, int n);
    void divide(u64 b, int n, bool sign);
    void strings(u8 op, const Pref&);
    void interrupt(int num, int code = -1, bool software = false);
    void setSegment(int s, u16 value);
    u16 segment(int s) const;
    u64 segmentBase(u16 selector, bool upper);
    void cpuid();
    void msr(bool write);
    void step();

    // A slot describes syntax only. Never cache a translated data address or
    // guest value. Re-read the instruction from RAM even on a cache hit.
    struct Cached {
        enum Kind : u8 {
            Slow,
            Mov,
            Load,
            Store,
            Extend,
            Lea,
            Binary,
            BinaryFromMem,
            BinaryToMem,
            ImmediateMem,
            TestMem,
            TestBitsMem,
            StoreLiteral,
            MoveIf,
            SetIf,
            IncDec,
            IncMem,
            Immediate,
            Shift,
            Test,
            TestBits,
            Cond,
            Jump,
            Call,
            Return,
            PushReg,
            PopReg,
            Literal,
            BitScan,
            Indirect,
            ByteSwap,
            Invert,
            Negate,
            Multiply,
            Exchange,
            LockedAdd,
            LockedCompare,
            XmmLoad,
            XmmStore,
            XmmXor,
            XmmEqual,
            XmmMin,
            XmmMask,
            XmmPacked,
            XmmShift,
            XmmGprLoad,
            XmmGprStore,
            XmmHalf,
            XmmFloat,
            XmmLowLoad,
            XmmLowStore,
            SignPair,
            Divide,
            Nop
        };

        u64 bytes = 0;
        i32 disp = 0, value = 0;
        Kind kind = Slow;
        u8 length = 0, width = 0, big = 0, a = 0, b = 0, fn = 0, index = 16, scale = 0;
        bool prefix = false, compat = false;
        u8 segment=0;
        u32 suffix=0;
        u64 constant() const {
            if(kind==Literal && big==8)return (u64(u32(disp))<<32)|u32(value);
            return u64(i64(value))&mask(width);
        }
        bool vectorOp() const {return kind>=XmmLoad && kind<=XmmLowStore;}
        bool alignedMove() const {return (kind==XmmLoad || kind==XmmStore) && fn;}
        bool unalignedMove() const {return (kind==XmmLoad || kind==XmmStore) && !fn;}
        void parse(const u8* p, u64 raw, bool compat32, bool native=false);
        bool packed(u8 prefix,u8 opcode,bool direct,bool wide,const u8*& p);
    };

    unsigned slots = 16384;
    std::unique_ptr<Cached[]> cache = std::make_unique<Cached[]>(slots);
    bool cached();
    void extended(Pref& p);
    void vector(u8 op, Pref& p);
    Xmm vread(Arg a, int n = 16);
    void vwrite(Arg a, const Xmm& v, int n = 16);
    void fx(u64 addr, bool restore, unsigned mask=3);
    void xstate(u64 addr, bool restore);
    void vex(u8 escape, Pref& p);
    void floating(u8 code, Pref& p);

  public:
    static constexpr u32 liveTickMask = 15;
    LongCpu(Machine& b, u64 entry, u64 params, u32 userTickMask = 0);
    void run(unsigned budget);
    std::string status() const;
    TranslationStats translationStats() const {
        if(blocks)return blocks->stats;
        TranslationStats s;s.unavailable=unavailable;return s;
    }
};
} // namespace layer

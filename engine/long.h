#pragma once
#include "media.h"
#include <array>
#include <bit>
#include <cstring>

namespace layer {
class Machine;
using i128 = __int128;
using u128 = unsigned __int128;

struct Xmm {
    std::array<u8, 16> b{};

    template <class T> T get(int i = 0) const {
        T v;
        std::memcpy(&v, b.data() + i * sizeof(T), sizeof(T));
        return v;
    }

    template <class T> void put(int i, T value) {
        std::memcpy(b.data() + i * sizeof(T), &value, sizeof(T));
    }
};

class LongCpu {
    friend class Checkpoint;
    friend struct DecodeTest;
    friend struct SseOperation;
    Machine& bus;
    u32 userTickMask;
    u32 tickMask = 0;
    u64 q[16]{}, ip = 0, flags = 2, start = 0;
    u64 fs = 0, gs = 0, kgs = 0, gdtr = 0, idtr = 0, tss = 0, ldt = 0;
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
    Xmm xmm[16]{};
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

    struct Pref {
        int segment = 0;
        bool opsize = false, addr = false;
        int rep = 0, rex = 0;

        int size() const { return rex & 8 ? 8 : opsize ? 2 : 4; }

        int R() const { return (rex & 4) << 1; }

        int X() const { return (rex & 2) << 2; }

        int B() const { return (rex & 1) << 3; }

        int reg(u8 m) const { return ((m >> 3) & 7) | R(); }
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
    u64 loadPhysical(u32 addr, int n) const;
    void storePhysical(u32 addr, int n, u64 v);

    // Remember a translated code page rather than decoded instructions.
    // Guest writes stay visible and an execute fault on either side of a
    // page boundary leaves IP unchanged.
    u64 codeTag = ~0ULL;
    const u8* code = nullptr;
    u64 fetchSlow(int n, u64 tag);

    u64 fetch(int n) {
        const u64 tag = (ip & ~4095ULL) | (cs & 3);
        const unsigned offset = ip & 4095;
        if (tag != codeTag || offset + n > 4096)
            return fetchSlow(n, tag);
        auto p = code + offset;
        u64 v = n == 1 ? *p : n == 2 ? le16(p) : n == 4 ? le32(p) : le64(p);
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
            IncDec,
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
            XmmLoad,
            XmmStore,
            XmmXor,
            XmmEqual,
            XmmMin,
            XmmMask,
            Nop
        };

        u64 bytes = 0;
        i32 disp = 0, value = 0;
        Kind kind = Slow;
        u8 length = 0, width = 0, big = 0, a = 0, b = 0, fn = 0, index = 16, scale = 0;
        bool prefix = false, compat = false;
        void parse(const u8* p, u64 raw, bool compat32);
    };

    static constexpr unsigned slots = 16384;
    std::unique_ptr<Cached[]> cache = std::make_unique<Cached[]>(slots);
    bool cached();
    void extended(Pref& p);
    void vector(u8 op, Pref& p);
    Xmm vread(Arg a, int n = 16);
    void vwrite(Arg a, const Xmm& v, int n = 16);
    void fx(u64 addr, bool restore);
    void floating(u8 code, Pref& p);

  public:
    static constexpr u32 liveTickMask = 15;
    LongCpu(Machine& b, u64 entry, u64 params, u32 userTickMask = 0);
    void run(unsigned budget);
    std::string status() const;
};
} // namespace layer

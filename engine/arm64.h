#pragma once
#include "memory.h"
#include "virt_input.h"
#include <atomic>
#include <bit>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace layer {
class Machine;
class Arm64Jit;
class Arm64Smp;

class Arm64 {
    friend class Checkpoint;
    friend class Arm64Jit;
    friend class Arm64Smp;
    friend struct Arm32;
    friend struct TranslationTest;

  public:
    static constexpr u64 base = 0x40000000;
    static constexpr u32 framebuffer = 0x20000000;
    static constexpr u32 hz = 62500000, gicBase = 0x8000000, cpuBase = 0x8010000, uartBase = 0x9000000;
    static constexpr u32 rtcBase = 0x9010000, batteryBase = 0x9020000;

    explicit Arm64(Machine& host, unsigned id = 0, Arm64* lead = nullptr);
    ~Arm64();

    void start(const Bytes& image, const Bytes& initrd, const std::string& arguments);
    void run(unsigned budget);
    unsigned onlineCount() const;
    unsigned coreCount() const;
    void type(const std::string& text);
    void key(int scan, bool down);
    std::string status() const;

    void debug(bool state) { trace = state; }

  private:
    Machine& m;
    static constexpr u32 N = 1u << 31, Z = 1u << 30, C = 1u << 29, V = 1u << 28, NZCV = N | Z | C | V;
    static constexpr u64 pageMask = ~4095ULL;

    struct Vec {
        u64 lo = 0, hi = 0;
    };

    struct Timer {
        u32 ctl = 0;
        u64 compare = UINT64_MAX;
    };

    u64 x[31]{}, sp[2]{}, pc = 0, here = 0;
    Vec vec[32]{};
    u32 ps = 0x3c5, fpcr = 0, fpsr = 0, last = 0;
    static constexpr u32 A32 = 16, Thumb = 32;
    bool compat32 = false;
    // Derived from the mounted board profile on each boot, including resume.
    // The step counter retains fractional timer ticks across short run calls.
    unsigned tickShift = 0;
    void advance(unsigned instructions);
    u64 vbar = 0, elr = 0, spsr = 0, far = 0, esr = 0, par = 0, context = 0;
    u64 tpidr[3]{}, cpacr = 0, mair = 0, sctlr = 0x30d00800, tcr = 0, ttbr[2]{};
    u64 exclusive = ~0ULL;
    unsigned exclusiveSize = 0;
    u32 cntkctl = 0;
    Timer timers[2];
    // The PL031 starts with host UTC and then follows the guest counter.
    // Clock changes and alarms remain private to this VM.
    u32 rtcLoad = 0, rtcMatch = 0;
    u64 rtcStart = 0, rtcDeadline = UINT64_MAX;
    bool rtcEnabled = false;
    u32 rtcNow() const;
    void scheduleAlarm(bool cleared);

    struct Transport {
        u64 desc = 0, driver = 0, device = 0;
        u32 bank = 0, driverBank = 0, high = 0, selector = 0, count = 0;
        bool ready = false;
    };

    Transport disks[6];
    VirtInput keyboard;
    u32 diskRead(unsigned index, u32 offset, unsigned size);
    void diskWrite(unsigned index, u32 offset, u32 value);
    std::deque<u8> input;
    u32 uart[16]{};
    u32 dist = 0, ctl = 0, pmr = 0xff, gicCfg[4]{};
    u64 enable = 65535, pending = 0, active = 0, group = 0;
    u8 priority[64]{};
    bool trace = false;
    unsigned coreId = 0;
    Arm64* primary = nullptr;
    struct SmpDeleter { void operator()(Arm64Smp*) const; };
    struct JitDeleter { void operator()(Arm64Jit*) const; };
    std::unique_ptr<Arm64Smp, SmpDeleter> smp;
    std::atomic<bool> isOnline{true};
    std::atomic<bool> wfi{false};
    std::atomic<u32> sgiPending{0};
    u32 seenTlbGen = 1;
    // All vCPUs can run together. Only publication of a code page,
    // monitored stores and device access require a quiescent bus.
    // One byte per physical RAM page, owned by the boot CPU.
    static constexpr u8 codeWatch = 1, reservationWatch = 2;
    std::vector<u8> watched;
    u64 codeStamp = 1;
    std::shared_mutex bus;
    std::shared_lock<std::shared_mutex>* execution = nullptr;
    bool editing = false;
    struct BusLock {
        Arm64& cpu;
        bool outer;
        explicit BusLock(Arm64&);
        ~BusLock();
        BusLock(const BusLock&) = delete;
    };
    Arm64& lead() { return primary ? *primary : *this; }
    Arm64& cpuAt(unsigned index);
    void reserveAddress(u64 physical, unsigned size);
    void clearExclusive();
    void beforeDma();
    void writeRam(u32 offset, unsigned size, u64 value);
    u64 readRam(u32 offset, unsigned size) const;
    friend class Machine;
    void initSmp(unsigned cores);
    u64 runCore(unsigned budget);
    void resetForCpuOn(u64 entry, u64 ctx);
    u64 psciCpuOn(u64 target, u64 entry, u64 ctx);
    u64 psciAffinityInfo(u64 target) const;
    void sendSgi(unsigned filter, unsigned targetMask, unsigned sgiId);
    void broadcastTlbInvalidate();
    void syncTlbShootdown();
    BusLock lockDevice() { return BusLock(*this); }
    std::unique_ptr<Arm64Jit, JitDeleter> jit;
    void invalidateJit();
    unsigned runJit(u32 codeOffset, unsigned budget);

    // The cached entries contain guest page addresses only, never host pointers.
    enum Access : unsigned { Read, Write, Execute };

    struct Translation {
        u64 key = 0;
        u32 address = 0, epoch = 0;
    };

    struct FastPage {
        u64 tag = ~0ULL;
        u8* host = nullptr;
    };

    static constexpr unsigned slots = 2048;
    Translation cache[3][slots];
    FastPage fast[2][slots];
    u64 fastStamp = 2;
    u32 epoch = 1;
    Translation& slot(u64 va, Access access) {
        return cache[access][((va >> 12) ^ (va >> 23)) & (slots - 1)];
    }
    static u64 pageKey(u64 va, bool user) { return (va & pageMask) | u64(user); }
    void invalidate();
    // Probe reports a translation fault without changing guest state.
    // Only the actual access delivers it; AT writes PAR instead.
    struct Mapping { u64 address; unsigned fault=0; };
    [[nodiscard]] Mapping probe(u64 va, Access access, bool asUser = false);
    [[nodiscard]] Mapping walk(u64 va, Access access, bool user);
    [[nodiscard]] bool translate(u64 va, Access access, u64& address, bool asUser = false);
    [[nodiscard]] bool load(u64 a, unsigned size, u64& value, bool asUser = false);
    [[nodiscard]] bool store(u64 a, unsigned size, u64 value, bool asUser = false);
    [[nodiscard]] bool codePage(u64 address, u32& page);
    void exception(u32 syndrome, u64 fault, u64 address, bool irq = false);
    [[nodiscard]] bool abort(u64 va, Access access, unsigned code);
    u32 readDevice(u64 addr, unsigned size);
    void writeDevice(u64 addr, unsigned size, u32 value);
    unsigned irq() const;
    u64 nextIrq = 0;
    void checkIrq();
    void sleep();
    u64 sysread(unsigned op);
    void syswrite(unsigned op, u64 value);
    void system(u32 i);
    void memory(u32 i);
    void vector(u32 i);
    void run32();
    void execute(u32 i);
    void step(u32 i);

    bool el1() const { return ps & 4; }

    u64 get(unsigned n) const { return n == 31 ? 0 : x[n]; }

    u64 regsp(unsigned n) const { return n == 31 ? sp[ps & 1] : x[n]; }

    void set(unsigned n, u64 v, bool wide = true) {
        if (n != 31)
            x[n] = wide ? v : u32(v);
    }

    void setsp(unsigned n, u64 v, bool wide = true) {
        if (n == 31)
            sp[ps & 1] = wide ? v : u32(v);
        else
            set(n, v, wide);
    }

    void flags(u64 a, u64 b, u64 result, bool wide);
    bool cond(unsigned c) const;

    static constexpr u64 mask(unsigned n) { return n >= 64 ? ~0ULL : ((1ULL << n) - 1); }

    static i64 sign(u64 v, unsigned bits) {
        u64 top = 1ULL << (bits - 1);
        return i64(((v & mask(bits)) ^ top) - top);
    }

    [[noreturn]] void unsupported(const char* reason) const;
};
} // namespace layer

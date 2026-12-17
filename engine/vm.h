#pragma once
#include "arm64.h"
#include "block.h"
#include "display.h"
#include "long.h"
#include "media.h"
#include "memory.h"
#include "pointer.h"
#include "smp.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <string>
#include <utility>

namespace layer {
enum Gpr { AX, CX, DX, BX, SP, BP, SI, DI };

enum SegNo { ES, CS, SS, DS, FS, GS, LD, TR };

enum Flag : u32 {
    CF = 1,
    PF = 4,
    AF = 16,
    ZF = 64,
    SF = 128,
    TF = 256,
    IF = 512,
    DF = 1024,
    OF = 2048,
    IOPL = 12288,
    NT = 16384,
    RF = 65536,
    VM = 131072,
    AC = 262144,
    ID = 1 << 21
};

constexpr u32 mathFlags = CF | PF | AF | ZF | SF | OF;

struct Segment {
    u16 selector = 0;
    u32 base = 0, limit = 0xffff, access = 0x93;

    bool big() const { return access & 0x4000; }
};

struct Operand {
    int reg = -1, seg = DS;
    u32 offset = 0;
};

struct Pic {
    u8 base = 8, mask = 0xff, pending = 0, service = 0, stage = 0;
    bool icw4 = false, single = false, readISR = false, automatic = false;
    void out(bool data, u8 v);
    int take(bool commit);
};

struct Ata {
    u8 feature = 0, error = 0, count = 1, sector = 1, cylLow = 0, cylHigh = 0, head = 0xa0, status = 0x50,
       command = 0, control = 0;
    std::array<u8, 512> data{};
    unsigned pos = 0, left = 0;
    u64 lba = 0;
};

struct Range {
    u32 address = 0;
    u16 limit = 0;
};

struct Prefix {
    int overrideSeg = -1;
    bool op32 = false, addr32 = false;
    u8 repeat = 0;
};

class Machine {
    friend class Arm64;
    friend class Checkpoint;
    friend class LongCpu;
    friend class BlockCache;
    friend class CpuCluster;
    friend class WinCpu;
    friend struct SseOperation;
    friend struct TranslationTest;
    std::unique_ptr<LongCpu> longCpu;
    std::unique_ptr<CpuCluster> cluster;
    unsigned requestedCores = 1;
    std::unique_ptr<Arm64> arm;
    Memory storage;
    // A proof never spans a host run boundary. Device writes and SIPI can
    // also touch RAM without going through the long-mode store helpers.
    u64 codeWindow=0;
    bool turnCacheActive=false;

  public:
    static constexpr int Columns = 80, Rows = 25;
    u32 r[8]{}, ip = 0, flags = 2, cr0 = 0x10, cr2 = 0, cr3 = 0, cr4 = 0;
    Segment seg[8];
    Range gdtr{}, idtr{0, 1023};
    const std::span<u8> ram;
    Display display;
    bool screenFirst = false;
    bool virtioGpu=false,graphics3D=false;
    bool translateBlocks=false;
    TranslationStats translationStats() const;
#ifdef LAYER_PROFILE
    profile::Dispatch dispatchStats;
    profile::Lane collectLanes();
#endif
#ifdef LAYER_CPU_PROFILE
    profile::CpuMeter* meter=nullptr;
#endif
    VirtGpu& gpu() {return blocks.gpu;}
    const VirtGpu& gpu() const {return blocks.gpu;}
    Pointer pointer;
    u64 steps = 0, ticks = 0;
    // The phone can yield an idle vCPU without slowing host-side regression runs.
    bool cooperative = false;
    // A foreground input hint, never checkpointed or used during boot.
    unsigned desktopBoost = 0;
    bool desktopTurns = false;
    bool fastTurns = true;
    u64 idleTicks = 0;
    // A scale factor only extends the idle time skipped before yielding
    // to the host. The timer still interrupts at each programmed tick.
    static constexpr u64 normalIdle = 190909; // about 10 ms at 16 * PIT
    u64 idleQuantum = normalIdle;

    void setIdleScale(unsigned scale) {
        idleQuantum = normalIdle * (scale == 8 || scale == 32 ? scale : 1);
    }

    bool halted = false, stopped = false, waiting = false, linuxBoot = false, reboot = false;
    std::string error, serial;
    int videoMode = 3, cursor = 0;
    bool cursorShown = true;
    std::array<u32, 256> palette{};
    explicit Machine(unsigned mib = 64);
    void setCores(unsigned n) {
        if (!n || n>maxCores || linuxBoot || arm)
            throw Error("虚拟核心范围为 1–8");
        requestedCores = n;
    }
    unsigned online() const { return cluster ? cluster->online() : arm ? arm->onlineCount() : 1; }
#ifdef __ANDROID__
    unsigned performanceThreads(std::span<int>);
#endif
    void boot(Image& image, Disk& disk, const Boot& b, Disk* destination = nullptr, bool fromHard = false,
              const std::string& cmdline = "", Image* externalInitrd = nullptr);
    void attachVolumes(const std::array<std::unique_ptr<Disk>, 6>& volumes) { blocks.attach(volumes); }
    void run(unsigned budget);
    bool key(int scan, int ascii, bool down = true);
    void keyboard(int scan, bool down);

    bool directTouch() const { return blocks.tablet.active() && !pointer.held(); }
    int touchIndex() const { return directTouch() ? blocks.tablet.reportIndex(ram) : -1; }

    int pointerMode() const { return directTouch() ? Pointer::Absolute : pointer.mode(); }

    void contact(int x, int y, bool down);
    void type(const std::string& text);
    std::string screen() const;
    std::string status() const;

    // Use a separate, unpublished file for saving. Restore only onto a fresh
    // boot of the same disks and configuration, before running any code.
    void saveState(const std::string& file, const Bytes& identity, Bytes console,
                   u64 allowance = UINT64_MAX);
    Bytes loadState(const std::string& file, const Bytes& identity);

    void setDebug(bool v) { debug = v; }

    void resetTranslations();
    u32 linearRead(u32 address, int n, bool supervisor = false);
    void linearWrite(u32 address, int n, u32 value, bool supervisor = false);
    void loadSeg(int index, u16 selector);
    void step();
    u32 alu(int op, u32 a, u32 b, unsigned n);

    static u32 mask(int n) { return n == 4 ? 0xffffffffu : (1u << (n * 8)) - 1; }

    static u32 sign(int n) { return 1u << (8 * n - 1); }

    static i32 signedValue(u32 v, int n) { return n == 1 ? i8(v) : n == 2 ? i16(v) : i32(v); }

  private:
    bool debug = false;
    u32 startIp = 0;
    int inhibit = 0;
    u32 irqFaults = 0;
    u64 tscBase = 0;
    u32 msrSysCS = 0, msrSysIP = 0, msrSysSP = 0;
    u64 efer = 0, pat = 0x0007040600070406ULL;

    struct Translation {
        u32 tag = 0, base = 0, epoch = 0;
    };

    u32 epoch = 0;
    Translation tlb[4096]{};
    u32 debugRegs[8]{};
    u16 fpuControl = 0x37f, fpuStatus = 0;
    std::array<double, 8> st{};
    u8 fpTag = 0;
    void saveFp(const Operand&, bool restore);
    u32 mxcsr = 0x1f80;
    Xmm xmm[8]{};
    Xmm mm[8]{};
    bool mmActive = false;
    Pic master, slave;
    Ata ata;
    BlockBus blocks;
    std::array<std::unique_ptr<Disk>,6> bundled;
    Disk* floppy = nullptr;
    Disk* hard = nullptr;
    Disk* optical = nullptr;
    u64 emuStart = 0, emuCount = 0;
    u8 bootDrive = 0;
    u8 crtcIndex = 0, dacIndex = 0, dacChannel = 0, port61 = 0, cmosIndex = 0;
    std::array<u8, 256> crtc{}, cmos{};
    u8 keyboardCommand = 0, kbdControl = 0x45;
    std::deque<u8> rawKeys, comIn;
    std::deque<u16> biosKeys;
    u8 serialRegs[8]{}, divisor[2]{1, 0};
    bool txInterrupt = false;
    u32 pitReload = 65536, pitLatch = 0, pitTemp = 0;
    u64 pitStart = 0, nextTick = 0;
    u8 pitAccess = 3, pitMode = 3;
    bool pitHigh = false, pitReadHigh = false, pitLatched = false;
    u32 biosTicks = 0;
    i64 bootTime = 0;
    u64 lastRtc = ~0ULL;
    std::array<u8, 128> calendar{};
    void updateCalendar();

    static u8 bcd(u8 value) { return (value / 10) * 16 + value % 10; }

    u32 pitCounter() const;
    void clocks();

    bool idleJump() {
        if (nextTick <= ticks || nextTick == UINT64_MAX)
            return false;
        if (cooperative)
            idleTicks += nextTick - ticks;
        ticks = nextTick;
        clocks();
        return master.take(false) >= 0 && idleTicks < idleQuantum;
    }

    void irq(int n);
    void serviceIRQ();
    u32 input(u16 port, int n);
    void output(u16 port, u32 data, int n);
    void serialEvent();
    void ataCommand(u8 cmd);
    void ataNext();
    void ataInterrupt();
    u32 ataRead(int n);
    void ataWrite(u32 value, int n);
    void bios(u8 number);
    void biosVideo();
    void biosDisk();
    void biosSystem();
    void tty(u8 c, u8 attr = 7);
    void cursorAt(unsigned x, unsigned y);
    void clearScreen(u8 attr = 7);
    void firmware();
    void bootLinux(Disk&, const Boot&, const std::string&, Image*);
    void setMode(int mode);
    void appendSerial(u8 c);

    bool protectedMode() const { return (cr0 & 1) && !(flags & VM); }

    unsigned cpl() const { return (flags & VM) ? 3 : protectedMode() ? seg[CS].selector & 3 : 0; }

    bool stack32() const { return seg[SS].big(); }

    u32 get(int index, int n) const {
        if (n == 1 && index >= 4)
            return (r[index - 4] >> 8) & 255;
        return r[index] & mask(n);
    }

    void set(int index, int n, u32 v) {
        if (n == 1 && index >= 4)
            r[index - 4] = (r[index - 4] & ~0xff00u) | ((v & 255) << 8);
        else
            r[index] = (r[index] & ~mask(n)) | (v & mask(n));
    }

    void flag(u32 bit, bool on) { flags = on ? flags | bit : flags & ~bit; }

    u32 physical(u32 addr, int n) const;
    u64 ioRead(u32 addr, int n) const;
    void ioWrite(u32 addr, int n, u64 value);
    void store(u32 addr, int n, u32 val);
    u32 translate(u32 addr, bool write, bool supervisor);
    u32 walk(u32 addr, bool write, bool user);
    u32 codeTag = ~0u;
    const u8* codePage = nullptr;
    u32 fetchSlow(u32 addr, u32 tag, int n);
    u32 fetch(int n);

    u8 next() { return u8(fetch(1)); }

    u32 data(int s, u32 off, int n) { return linearRead(seg[s].base + off, n); }

    void put(int s, u32 off, int n, u32 v) { linearWrite(seg[s].base + off, n, v); }

    Operand decode(u8 modrm, const Prefix&);

    u32 read(const Operand& o, int n) { return o.reg >= 0 ? get(o.reg, n) : data(o.seg, o.offset, n); }

    void write(const Operand& o, int n, u32 v) {
        if (o.reg >= 0)
            set(o.reg, n, v);
        else
            put(o.seg, o.offset, n, v);
    }

    void push(u32 value, int n);
    u32 pop(int n);
    void incStack(u32 n);

    void jump(u32 addr, int n) { ip = addr & mask(n); }

    bool test(int cond) const;
    void szp(u32 result, int n);
    u32 shift(int op, u32 a, unsigned count, int n);
    void multiply(u32 b, int n, bool isSigned);
    void divide(u32 b, int n, bool isSigned);
    u32 imul(u32 a, u32 b, int n);
    void strings(u8 code, const Prefix&);
    void extended(const Prefix&);
    void vector(u8 code, const Prefix&);
    void floating(u8 code, const Prefix&);
    Segment descriptor(u16 selector);
    void branchFar(u16 sel, u32 target, int n, bool call);
    void interrupt(int number, int code = -1, bool software = false);
    void retFar(int n, bool restoreFlags, u16 extra);
    void setFlags(u32 f, int width, unsigned oldCpl);
    void cpuid();
    [[noreturn]] void unimplemented(const std::string& text) const;
};
} // namespace layer

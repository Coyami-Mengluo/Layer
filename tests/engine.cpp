#include "partition.h"
#include "vm.h"
#include "translation.h"
#include "graphics.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace layer;

// Compare the two decode paths on the same register file and guest memory.
// Reusing the same addresses exercises replacement and modified guest code.
namespace layer {
struct GraphicsTest {
    // Simulate a stream with an already latched desktop. Any extra display()
    // here would require an EGL surface even though only the pointer changed.
    static void cursor(){
        Display output;
        output.configure(800,600);
        VirtGpu gpu;
        gpu.output=&output;
        gpu.stream=true;
        gpu.selected=1;
        gpu.region={0,0,800,600};
        gpu.objects[1].rendered=true;
        auto& sprite=gpu.objects[2];
        sprite.w=sprite.h=64;
        sprite.pixels.resize(64*64*4);
        put32(sprite.pixels.data(),0xff0000ff);
        Bytes packet(56),pointer(16+64*64*4);
        put32(packet.data(),0x300);put32(packet.data()+40,2);
        put32(packet.data()+44,2);put32(packet.data()+48,3);
        gpu.moveCursor(packet);
        gfx::ensure(output.dirty() && gpu.cursorOnly(),"cursor can wait for the periodic poll");
        gfx::ensure(gpu.publish(false,pointer)==(VirtGpu::PointerOnly|VirtGpu::NewShape) &&
                    le32(pointer.data())==u32(-2) && le32(pointer.data()+16)==0xff0000ff,
                    "first cursor image");
        put32(packet.data(),0x301);
        for(unsigned i=1;i<=512;++i){
            put32(packet.data()+28,i);
            gpu.moveCursor(packet);
            gfx::ensure(gpu.publish(false,pointer)==VirtGpu::PointerOnly &&
                        le32(pointer.data())==i-2 && !gpu.publish(false,pointer),"cursor-only frame");
        }
        put32(packet.data()+28,UINT32_MAX);
        gpu.moveCursor(packet);
        gfx::ensure(gpu.publish(false,pointer)==VirtGpu::PointerOnly && !le32(pointer.data()+8),
                    "hidden cursor");
        gpu.present({5,5,2,2});
        put32(packet.data()+28,40);
        gpu.moveCursor(packet);
        gfx::ensure(gpu.streamDirty && output.dirty() && !gpu.cursorOnly(),
                    "move did not erase pending desktop update");
        gpu.disableScanout();
        gfx::ensure(output.dirty() && !gpu.cursorOnly(),"disabled scanout requests immediate blanking");
    }
};

struct DecodeTest {
    static void strings() {
        auto left = std::make_unique<Machine>(4), right = std::make_unique<Machine>(4);
        Machine &normal = *left, &bulk = *right;
        auto cpu1=std::make_unique<LongCpu>(normal,0,0),cpu2=std::make_unique<LongCpu>(bulk,0,0);
        LongCpu &a=*cpu1,&b=*cpu2;
        a.cr0 = b.cr0 = 0x11;
        constexpr u32 base = 0x20000, length = 0x4000;
        unsigned cases = 0;
        for (int n : {1, 2, 4, 8})
            for (bool copy : {true, false})
                for (int count : {0, 1, 7, 8, 19, 128, 255, 256, 257, 1025})
                    for (unsigned test = 0; test < 16; ++test) {
                        LongCpu::Pref p;
                        p.rep = 0xf3;
                        p.rex = n == 8 ? 8 : 0;
                        p.opsize = n == 2;
                        p.addr = test & 1;
                        for (u32 i = 0; i < length; ++i)
                            normal.ram[base + i] = u8(i * 37 + i / 67);
                        std::memcpy(&bulk.ram[base], &normal.ram[base], length);
                        a.flags = b.flags = (test & 2) ? DF | 2 : 2;
                        a.ip = b.ip = 0x8102;
                        a.start = b.start = 0x8100;
                        a.q[AX] = b.q[AX] = test & 4 ? 0 : 0x0123456789abcdefULL;
                        a.q[CX] = b.q[CX] = count;
                        a.q[SI] = b.q[SI] = base + 0x1003 + (p.addr ? (1ULL << 32) : 0);
                        a.q[DI] = b.q[DI] = base + ((test & 8) ? (test & 4 ? 0x1007 : 0x1ffb) : 0x2005);
                        u8 opcode = (copy ? 0xa4 : 0xaa) + (n != 1);
                        b.strings(opcode, p);
                        p.segment = 0x3e; // Flat DS forces one-element-at-a-time execution.
                        a.strings(opcode, p);
                        if (a.ip != b.ip || a.flags != b.flags || std::memcmp(a.q, b.q, sizeof(a.q)) ||
                            std::memcmp(&normal.ram[base], &bulk.ram[base], length))
                            throw std::runtime_error("REP prefix, page boundary or overlap");
                        ++cases;
                    }
        std::cout << cases << " paired REP MOVS/STOS checks OK\n";
    }

    static void compare() {
        auto left=std::make_unique<Machine>(4),right=std::make_unique<Machine>(4);
        Machine &main=*left,&fast=*right;
        auto cpu1=std::make_unique<LongCpu>(main,0,0),cpu2=std::make_unique<LongCpu>(fast,0,0);
        LongCpu &ref=*cpu1,&trial=*cpu2;
        // Identity physical addressing keeps random memory operands local
        // to this synthetic machine and allows testing arbitrary displacements.
        ref.cr0 = trial.cr0 = 0x11;
        u64 seed = 0xbaddeaf2b6ae6071ULL;
        auto random = [&] {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            return seed;
        };
        const u8 ops[] = {0x00, 0x01, 0x02, 0x03, 0x09, 0x10, 0x13, 0x18, 0x1b, 0x20, 0x23, 0x29, 0x31,
                          0x38, 0x3b, 0x50, 0x54, 0x58, 0x5c, 0x75, 0x7e, 0x80, 0x81, 0x83, 0x84, 0x85,
                          0x88, 0x89, 0x8a, 0x8b, 0x8d, 0x90, 0xb9, 0xc0, 0xc1, 0xc3, 0xd0, 0xd1, 0xd2,
                          0xd3, 0xe8, 0xe9, 0xeb, 0xf6, 0xf7, 0x63, 0xc6, 0xc7, 0xa9, 0xa8, 0x05, 0x3c,
                          0xb4, 0x3d, 0x34, 0x2d, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f};
        const u8 ext[] = {0x1f, 0x85, 0xb6, 0xb7, 0xbe, 0xbf, 0x41, 0x44, 0x4c, 0xbc, 0xbd};
        unsigned checked = 0;
        for (unsigned round = 0; round < 500000; ++round) {
            ref.compat32 = trial.compat32 = round & 1;
            const u32 addr = 0x10400 + (round & 15);
            auto* p = main.ram.data() + addr;
            put64(p, random());
            put64(p + 8, random());
            u8* s = p;
            if (random() & 1)
                *s++ = 0x40 | (random() & 15);
            auto op = *s++ = ops[random() % std::size(ops)];
            if (op == 0x0f)
                *s++ = ext[random() % std::size(ext)];
            if (random() & 1)
                *s |= 0xc0;
            if ((random() & 3) == 1)
                put32(s + 1, u32(i32(random() & 255) - 128));
            std::memcpy(fast.ram.data() + addr, p, 16);
            ref.ip = trial.ip = addr;
            ref.flags = trial.flags = (random() & mathFlags) | 2;
            for (int i = 0; i < 16; ++i)
                ref.q[i] = trial.q[i] = (random() & 3) ? (0x20000 + (random() & 0x1ffff)) : random();
            ref.q[SP] = trial.q[SP] = 0x50000 + (random() & 0x3ff);
            trial.codeTag = 0x10000;
            trial.code = fast.ram.data() + 0x10000;
            // F7 /6 and /7 can raise #DE even with valid memory. Require
            // identical exceptions, IP, flags, registers and RAM.
            bool handled=true,fastDivideFault=false;
            try{handled=trial.cached();}
            catch(Fault f){
                if(op!=0xf7 || f.number!=0 || f.code!=-1)throw;
                fastDivideFault=true;
            }
            if (!handled) {
                if (trial.ip != addr || ref.flags != trial.flags)
                    throw std::runtime_error("fallback changed CPU state");
            } else {
                ++checked;
                bool refDivideFault=false;
                try{ref.step();}
                catch(Fault f){
                    if(op!=0xf7 || f.number!=0 || f.code!=-1)throw;
                    refDivideFault=true;
                }
                if (refDivideFault!=fastDivideFault || trial.ip != ref.ip || ref.flags != trial.flags ||
                    std::memcmp(ref.q, trial.q, sizeof(ref.q)))
                    throw std::runtime_error("decoder mismatch at round " + std::to_string(round) +
                                             " op " + std::to_string(op));
            }
            if ((round & 1023) == 0 || round == 499999)
                if (std::memcmp(main.ram.data(), fast.ram.data(), main.ram.size()))
                    throw std::runtime_error("decoder memory mismatch " + std::to_string(round));
        }
        // These identical bytes start with REX.W in long mode and DEC EAX
        // in compatibility mode. No write to the page between the two runs.
        trial.compat32 = false;
        trial.ip = 0x10400;
        put64(fast.ram.data() + trial.ip, 0xd88948);
        trial.q[3] = 1234;
        if (!trial.cached() || trial.q[0] != 1234 || trial.ip != 0x10403)
            throw std::runtime_error("long mode REX");
        trial.ip = 0x10400;
        trial.compat32 = true;
        if (!trial.cached() || trial.q[0] != 1233 || trial.ip != 0x10401)
            throw std::runtime_error("compatibility mode reused long decode");
        trial.compat32 = false;
        trial.ip = 0x10ffe;
        if (trial.cached())
            throw std::runtime_error("instruction at page boundary");
        if (checked < 330000)
            throw std::runtime_error("insufficient coverage");
        std::cout << checked << " paired x86-64 and compatibility-mode instruction checks OK\n";
        // Exercise real prefix combinations as well as invalid combinations
        // which must fall back without changing the instruction pointer.
        const u8 packed[] = {0x10, 0x11, 0x28, 0x29, 0x6f, 0x7f, 0x74, 0xef, 0xda, 0xd7};
        unsigned vectors = 0;
        for (unsigned i = 0; i < 20000; ++i) {
            const u32 loc = 0x10420;
            auto* p = &main.ram[loc];
            ref.ip = trial.ip = loc;
            ref.compat32 = trial.compat32 = i & 1;
            ref.flags = trial.flags = 2 | (random() & mathFlags);
            for (int k = 0; k < 16; ++k) {
                ref.xmm[k].put<u64>(0, random());
                ref.xmm[k].put<u64>(1, random());
                trial.xmm[k] = ref.xmm[k];
                ref.q[k] = trial.q[k] = 0x30000 + (random() & 0x1fff);
            }
            auto* s = p;
            if ((i & 15) < 2) {
                put32(p, i & 1 ? 0xfb1e0ff3 : 0xfa1e0ff3);
            } else if ((i & 15) < 5) {
                if (i & 1)
                    *s++ = 0xf2;
                *s++ = 0xff;
                *s++ = ((random() & 1) ? 0x10 : 0x20) | (random() & 3) | (random() & 0xc0);
                put32(s, 77);
            } else {
                const u8 op = packed[random() % std::size(packed)];
                if (op >= 0x6f)
                    *s++ = (op == 0x6f || op == 0x7f) && (random() & 1) ? 0xf3 : 0x66;
                else if (random() & 1)
                    *s++ = 0x66;
                if (!trial.compat32)
                    *s++ = 0x40 | (random() & 15);
                *s++ = 0x0f;
                *s++ = op;
                const unsigned mod =
                        (op == 0x7f || op <= 0x6f) && (random() & 1) ? (random() & 0x40) : 0xc0;
                *s++ = (random() & 0x3b) | mod;
                put32(s, 83);
            }
            std::memcpy(&fast.ram[loc], p, 16);
            // Random MOVAPS/MOVAPD/MOVDQA addresses include mandatory #GP.
            // Both paths must agree, including the absence of side effects.
            auto checked=[&](LongCpu& cpu,bool fastPath) {
                try {
                    if (!fastPath) cpu.step();
                    else if (!cpu.cached())
                        throw std::runtime_error("missing XMM or indirect fast path");
                    return false;
                } catch (Fault f) {
                    if (f.number!=13 || f.code!=0) throw;
                    return true;
                }
            };
            if (checked(trial,true)!=checked(ref,false))
                throw std::runtime_error("unaligned vector fault mismatch");
            if (trial.ip != ref.ip || trial.flags != ref.flags ||
                std::memcmp(ref.q, trial.q, sizeof(ref.q)) ||
                std::memcmp(ref.xmm, trial.xmm, sizeof(ref.xmm)) ||
                std::memcmp(&main.ram[0x2ff00], &fast.ram[0x2ff00], 0x2200))
                throw std::runtime_error("packed or indirect mismatch " + std::to_string(i));
            ++vectors;
        }
        trial.compat32 = false;
        trial.ip=0x10420;
        trial.q[CX]=0x123456789abcdef0ULL;
        trial.q[AX]=0x1111222233334444ULL;
        put32(&fast.ram[trial.ip],0x90c18966u);
        if(!trial.cached() || trial.q[CX]!=0x123456789abc4444ULL || trial.ip!=0x10423)
            throw std::runtime_error("16-bit MOV clobbered high bits");
        for (u32 raw : {0x90c189f0u, 0xc1b10ff0u, 0xc1580ff3u, 0xc1100ff2u, 0x00850f66u}) {
            trial.ip = 0x10420;
            put32(&fast.ram[trial.ip], raw);
            if (trial.cached() || trial.ip != 0x10420)
                throw std::runtime_error("invalid prefix fast path");
        }
        trial.ip = 0x10420;
        put32(&fast.ram[trial.ip], 0xc1ef0f66);
        trial.cr0 |= 8;
        try {
            trial.cached();
            throw std::runtime_error("missing SIMD device-not-available exception");
        } catch (const Fault& f) {
            if (f.number != 7)
                throw;
        }
        std::cout << vectors << " paired XMM, indirect branch and ENDBR checks OK\n";
    }
};
} // namespace layer

namespace {
void require(bool ok, const std::string& what) {
    if (!ok)
        throw std::runtime_error("Check failed: " + what);
}

template <class F> void bad(F f, const char* context) {
    try {
        f();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(std::string("Expected a controlled error: ") + context);
}

void bootLab(const std::string& name) {
    Image image(name);
    Boot config = inspect(image);
    require(config.bootable() && !config.longKernel, "bootable sample " + name);
    Disk disk(image);
    Machine vm(8);
    vm.boot(image, disk, config);
    vm.run(200000);
    require(vm.error.empty() && vm.waiting &&
                    vm.screen().find("Your virtual machine is running.") != std::string::npos,
            "BIOS and keyboard " + name);
    vm.type("Layer");
    vm.run(200000);
    require(vm.screen().find("> Layer") != std::string::npos, "keyboard echo");
    vm.type("\r");
    vm.run(4500000);
    require(vm.videoMode == 0x13, "VGA display");
    auto p = vm.ram.begin() + 0xa0000;
    require(!std::all_of(p, p + 64000, [&](u8 v) { return v == *p; }), "nonempty display");
    vm.type("x");
    vm.run(2000000);
    require(vm.videoMode == 3, "return to text mode");
    vm.type("\033");
    vm.run(100000);
    require(vm.stopped && vm.error.empty(), "clean poweroff");
}

void checkPrivateTarget() {
    const Bytes mark = {0x51, 0x46, 0x49, 0xfb, 0x7f, 0x80};
    {
        File blank("test.raw", "w+b");
        bad([&] { Disk disk(Disk::PrivateBlank{blank}); }, "no zero-length target");
        Bytes zeros(8192, 0);
        blank.write(0, zeros.data(), zeros.size());
        Disk disk(Disk::PrivateBlank{blank});
        require(disk.size() == 8192 && disk.writable(), "sparse target geometry");
        disk.write(0, mark.data(), mark.size());
        disk.write(4093, mark.data(), mark.size());
        disk.write(8191, mark.data(), 1);
        bad([&] { disk.write(8191, mark.data(), 2); }, "private disk end");
        bad([&] { disk.read(UINT64_MAX, zeros.data(), 2); }, "private disk overflow");
        disk.sync();
    }
    File reopened("test.raw", "r+b");
    Disk d(Disk::PrivateBlank{reopened});
    Bytes bytes(8192);
    d.read(0, bytes.data(), bytes.size());
    require(std::equal(mark.begin(), mark.end(), bytes.begin()) &&
                    std::equal(mark.begin(), mark.end(), bytes.begin() + 4093) &&
                    bytes.back() == mark.front() && d.size() == 8192,
            "persistent raw target ignores guest file signature");
}

void checkOverlay() {
    Image image("v3.qcow2");
    auto original = image.read(0, image.size());
    const Bytes changes(4500, 0x6b);
    {
        Disk disk(image, "overlay");
        disk.write(4090, changes.data(), changes.size());
        disk.write(65534, changes.data(), 32);
        disk.write(image.size() - 1, changes.data(), 1);
        bad([&]() { disk.write(image.size(), changes.data(), 1); }, "write past disk");
        disk.flush();
    }
    {
        Disk reopened(image, "overlay");
        Bytes got(changes.size());
        reopened.read(4090, got.data(), got.size());
        require(got == changes, "write survived close");
        reopened.read(65534, got.data(), 32);
        require(got[0] == 0x6b && got[31] == 0x6b, "across QCOW2 cluster");
        bad([&]() { reopened.read(UINT64_MAX, got.data(), 1); }, "overflowing read");
        require(original == image.read(0, image.size()), "original unchanged");
        Disk immutable(image);
        bad([&]() { immutable.write(0, changes.data(), changes.size()); }, "read-only media");
    }
    bad([&]() { Disk invalid(image, "broken.delta"); }, "truncated overlay");
}

struct Ring {
    static constexpr u16 port = 0xc000;
    Bytes mem = Bytes(65536);
    BlockBus bus;
    int irq = -1;
    u16 count = 0;

    u32 read(u16 reg, int n) {
        u32 value = 0;
        require(bus.input(reg, n, value), "device read");
        return value;
    }

    void write(u16 reg, int n, u32 value) {
        require(bus.output(reg, n, value, irq, mem), "device write");
    }

    void attach(Disk& disk, bool readonly) {
        bus.attach(readonly ? &disk : nullptr, readonly ? nullptr : &disk);
        write(0xcf8, 4, readonly ? 0x80000800 : 0x80001000);
        require(read(0xcfc, 4) == 0x10011af4, "PCI identity");
        write(0xcf8, 4, readonly ? 0x80000804 : 0x80001004);
        write(0xcfc, 2, 5);
        if (!readonly) {
            write(0xcf8, 4, 0x80001010);
            write(0xcfc, 4, port | 1);
        }
        write(port + 18, 1, 3);
        u32 offered = read(port, 4);
        require(bool(offered & 32) == readonly, "read-only feature");
        require((offered & 6) == 6, "size and segment limits advertised");
        write(port + 4, 4, offered);
        write(port + 14, 2, 0);
        require(read(port + 12, 2) == 128, "queue length");
        write(port + 8, 4, 1);
        write(port + 18, 1, 7);
        require(read(port + 20, 4) == disk.size() / 512, "capacity");
        require(read(port + 28, 4) == 65536 && read(port + 32, 4) == 16,
                "limit each virtio request to one MiB");
    }

    void desc(int i, u64 address, u32 size, u16 flags, u16 next) {
        u8* d = mem.data() + 0x1000 + 16 * i;
        put64(d, address);
        put32(d + 8, size);
        put16(d + 12, flags);
        put16(d + 14, next);
    }

    void setup(u32 type, u64 sector) {
        desc(0, 0x3000, 16, 1, 1);
        desc(1, 0x4000, 512, type == 1 ? 1 : 3, 2);
        desc(2, 0x5000, 1, 2, 0);
        put32(mem.data() + 0x3000, type);
        put64(mem.data() + 0x3008, sector);
        mem[0x5000] = 0xff;
    }

    u32 kick() {
        put16(mem.data() + 0x1802, ++count);
        write(port + 16, 2, 0);
        require(irq == 10 || irq == 11, "interrupt raised");
        require(read(port + 19, 1) == 1 && read(port + 19, 1) == 0, "interrupt acknowledgement");
        require(le16(mem.data() + 0x2002) == count, "completion count");
        return le32(mem.data() + 0x2008 + 8 * ((count - 1) % 128));
    }
};

void checkVirtio() {
    Image base("lab.img");
    Disk original(base);
    Disk target(base, "virtio.delta");
    Ring source;
    source.attach(original, true);
    source.setup(0, 0);
    require(source.kick() == 513 && source.mem[0x5000] == 0 && source.mem[0x41ff] == 0xaa, "sector zero");
    source.setup(1, 0);
    require(source.kick() == 1 && source.mem[0x5000] == 1, "reject ISO write");
    Ring r;
    r.attach(target, false);
    r.setup(1, 19);
    r.mem[0x4000] = 123;
    require(r.kick() == 1 && !r.mem[0x5000], "writable disk");
    r.setup(0, 19);
    r.mem[0x4000] = 0;
    require(r.kick() == 513 && r.mem[0x4000] == 123, "data round trip");
    r.setup(0, UINT64_MAX);
    require(r.kick() == 1 && r.mem[0x5000] == 1, "sector wrap");
    r.setup(0, 0);
    r.desc(1, UINT64_MAX, 512, 3, 2);
    require(r.kick() == 0, "DMA outside memory");
    r.setup(0, 0);
    r.desc(1, 0x4000, 512, 3, 0);
    require(r.kick() == 0, "ring cycle");
    r.setup(0, 0);
    r.desc(1, 0x4000, 512, 3, 129);
    require(r.kick() == 0, "descriptor bounds");
    r.setup(0, 0);
    r.desc(1, 0x4000, 512, 3, 2);
    r.desc(2, 0x5000, 0, 2, 0);
    require(r.kick() == 0, "empty status area");
    r.setup(0, 0);
    for (int i = 0; i < 145; i++)
        require(r.kick() == 513, "ring wrap");
    r.write(Ring::port + 8, 4, UINT32_MAX);
    r.write(Ring::port + 16, 2, 0);
    require(r.read(Ring::port + 18, 1) & 128, "invalid queue address");
    r.write(Ring::port + 18, 1, 0);
    require(!r.read(Ring::port + 8, 4), "reset");
}

void checkTablet() {
    BlockBus pci;
    Bytes ram(8192);
    int line = -1;
    u32 result = 0;
    auto config = [&](u8 reg) {
        require(pci.output(0xcf8, 4, 0x80001800 | reg, line, ram) && pci.input(0xcfc, 4, result),
                "PCI input selection");
        return result;
    };
    require(config(0) == UINT32_MAX, "no touchscreen before configuring a display");
    auto& t = pci.tablet;
    t.attach(true);
    require(config(0) == 0x10521af4 && config(0x34) == 0x40 && config(0x40) == 0x01105009,
            "touchscreen PCI vendor and capabilities");
    const u32 bar = config(0x10);
    require(t.mapped(bar) && !t.mapped(bar - 1) && !t.mapped(bar + 4096), "MMIO window");
    auto write = [&](u32 a, int n, u64 value) { t.store(bar + a, n, value, ram); };
    auto read = [&](u32 a, int n) { return t.load(bar + a, n); };
    write(0x300, 2, 0x10);
    require(read(0x302, 1) == 1 && read(0x308, 1) == 2, "direct input property");
    write(0x300, 2, 0x311);
    require(read(0x302, 1) == 1 && read(0x308, 1) == 3, "absolute axes");
    write(0x300, 2, 0x112);
    require(read(0x302, 1) == 20 && read(0x30c, 4) == 2047, "axis range");
    write(0x300, 2, 0x712);
    require(!read(0x302, 1), "invalid axis");
    write(20, 1, 11);
    require(!(read(20, 1) & 8), "reject missing version bit");
    write(24, 2, 2);
    write(28, 2, 1);
    require(!read(28, 2) && (read(20, 1) & 64), "tiny event queue cannot hold one report");
    auto configure = [&] {
        write(20, 1, 0);
        write(20, 1, 3);
        write(0, 4, 1);
        require(read(4, 4) == 1, "device features");
        write(8, 4, 1);
        write(12, 4, 1);
        write(20, 1, 11);
        write(22, 2, 0);
        write(24, 2, 8);
        write(32, 4, 1024);
        write(36, 4, 0);
        write(40, 8, 2048);
        write(48, 8, 3072);
        write(28, 2, 1);
        write(20, 1, 15);
        require(t.active(), "input queue ready");
        std::fill(ram.begin(), ram.end(), 0);
        for (unsigned i = 0; i < 8; i++) {
            auto d = ram.data() + 1024 + i * 16;
            put64(d, 4096 + i * 8);
            put32(d + 8, 8);
            put16(d + 12, 2);
            put16(ram.data() + 2052 + 2 * i, i);
        }
    };
    configure();
    require(t.reportIndex(std::span<const u8>{})==-1,"touch timing cannot read outside RAM");
    put16(ram.data() + 2050,8);
    t.contact(5,7,true,ram);
    require(t.reportIndex(ram)==8,"publishing a press is not driver recycling");
    put16(ram.data() + 2050,12);
    require(t.reportIndex(ram)==12,"driver recycled four touch descriptors");
    put16(ram.data() + 2050,13);
    require(t.reportIndex(ram)==-1,"ignore malformed recycling count");
    configure();
    put16(ram.data() + 2050, 3);
    t.contact(1309, 862, true, ram);
    require(t.reportIndex(ram)==-1,"partial report should not accelerate release");
    require(!le16(ram.data() + 3074) && t.irq() < 0, "wait for a complete group");
    put16(ram.data() + 2050, 8);
    write(0x100, 2, 0);
    t.contact(1309, 862, false, ram);
    require(le16(ram.data() + 3074) == 8 && t.irq() == 9, "input interrupt");
    auto events = ram.data() + 4096;
    require(le32(events) == 0x14a0001u && le32(events + 4) == 1 && le32(events + 12) == 1309 &&
                    le32(events + 20) == 862 && le32(events + 24) == 0 && le32(events + 36) == 0,
            "press, axes, sync, release");
    require(read(0x200, 1) == 1 && t.irq() < 0, "read ISR clears interrupt");
    for (int i = 0; i < 500; ++i)
        t.contact(i, i, true, ram);
    t.contact(3000, -1, false, ram);
    put16(ram.data() + 2050, 16);
    write(0x100, 2, 0);
    require(le16(ram.data() + 3074) == 16 && le32(events + 12) == 499 && le32(events + 36) == 0 &&
                    le32(events + 44) == 2047 && le32(events + 52) == 0,
            "ring wrap and pending release");
    for (int invalid = 0; invalid < 5; ++invalid) {
        configure();
        put16(ram.data() + 2050, invalid == 4 ? 9 : 8);
        auto last = ram.data() + 1024 + 48;
        if (invalid == 0)
            put64(last, UINT64_MAX - 3);
        if (invalid == 1)
            put16(last + 12, 0);
        if (invalid == 2)
            put32(last + 8, 7);
        if (invalid == 3)
            put16(ram.data() + 2052 + 6, 9);
        t.contact(1, 1, true, ram);
        require(!t.active() && (read(20, 1) & 64) && !le16(ram.data() + 3074) && !le32(events),
                "reject invalid buffers before writing");
    }
    configure();
    write(20, 1, 0);
    require(!t.active() && t.irq() < 0 && !read(20, 1), "device reset");
}

void checkIdleSpeed() {
    // A one-millisecond timer with a handler that increments BX then
    // acknowledges IRQ0. The same number of interrupts must fire per tick.
    auto wait = [](unsigned scale) {
        Machine vm(4);
        vm.cooperative = true;
        vm.setIdleScale(scale);
        vm.r[SP] = 0x9000;
        vm.ip = 0x600;
        const u8 init[] = {0xfa, 0xb0, 0xfe, 0xe6, 0x21, 0xb0, 0x34, 0xe6, 0x43, 0xb0, 0xa9,
                           0xe6, 0x40, 0xb0, 4,    0xe6, 0x40, 0xfb, 0xf4, 0xeb, 0xfd};
        const u8 timer[] = {0x43, 0xb0, 0x20, 0xe6, 0x20, 0xcf};
        std::memcpy(vm.ram.data() + vm.ip, init, sizeof init);
        put16(vm.ram.data() + 8 * 4, 0x700);
        std::memcpy(vm.ram.data() + 0x700, timer, sizeof timer);
        vm.run(40000);
        require(vm.error.empty() && vm.halted && vm.idleTicks >= vm.idleQuantum,
                "cooperative HLT returned after budget");
        return vm.r[BX];
    };
    const u32 normal = wait(1), quick = wait(8), fastest = wait(32);
    require(normal > 0 && normal == wait(0) && normal == wait(33) && quick >= normal * 7 &&
                    fastest >= quick * 3,
            "idle scale preserves timer service");
}

void checkCheckpoint() {
    const Bytes id(32, 0x42), console{0, 1, 2, 0, 0xff, 0x76};
    Image demo("lab64.img");
    const Boot boot = inspect(demo);
    Disk disk(demo);
    auto create = [&](int size = 69) {
        auto p = std::make_unique<Machine>(size);
        p->display.configure(643, 414);
        p->boot(demo, disk, boot);
        return p;
    };
    auto original = create();
    bad([&] { original->saveState("short-write", id, console, 1024); }, "honor storage budget");
    require(!original->stopped, "can continue after failed save");
    original->saveState("early", id, console);
    auto early = create();
    early->loadState("early", id);
    require(!early->display.dirty(), "do not hide serial output before the first framebuffer write");
    early.reset();
    original->run(50000);
    original->type("add 42949");
    original->run(12000);
    original->type("67296 ");
    original->display.write(Display::base + 31, 4, 0x003298ca);
    original->display.clean();
    original->pointer.command(0xf4);
    original->pointer.report(27, 13, true);
    original->ram.back() = 0xb7;
    original->saveState("sleep", id, console);
    require(File("sleep").size < (2 << 20), "skip empty guest memory");
    auto restored = create();
    restored->ram[0x2000000] = 0x7b;
    require(restored->loadState("sleep", id) == console, "terminal was restored");
    require(restored->steps == original->steps && restored->ticks == original->ticks &&
                    restored->status() == original->status() && restored->serial == original->serial &&
                    !std::memcmp(restored->ram.data(), original->ram.data(), original->ram.size()),
            "restored RAM, time and registers");
    for (auto* cpu : {restored.get(), original.get()})
        require(cpu->pointer.mode() == Pointer::Relative && cpu->pointer.pop() == 0xfa &&
                        cpu->pointer.pop() == 41,
                "pointer and queued input");
    require(restored->display.top() == 0 && restored->display.bottom() == 414 &&
                    restored->display.read(Display::base + 31, 4) == 0x003298ca,
            "redraw framebuffer");
    for (auto* cpu : {restored.get(), original.get()}) {
        cpu->type("1\r");
        cpu->run(50000);
        require(cpu->halted && cpu->serial.find("4294967297\r\n") != std::string::npos,
                "continue a partial command");
    }
    require(restored->steps == original->steps && restored->status() == original->status(),
            "same continuation");
    restored.reset();
    original.reset();
    bad([&] { create(70)->loadState("sleep", id); }, "wrong RAM");
    bad([&] { create()->loadState("sleep", Bytes(32, 0x43)); }, "wrong machine or disk");
    {
        File f("sleep", "r+b");
        u8 end = 7;
        f.write(f.size, &end, 1);
        f.flush();
    }
    bad([&] { create()->loadState("sleep", id); }, "trailing bytes");
    {
        File from("sleep");
        Bytes b(from.size - 1);
        from.read(0, b.data(), b.size());
        b[b.size() - 5] ^= 1;
        File("damaged", "wb").write(0, b.data(), b.size());
        File("partial", "wb").write(0, b.data(), b.size() / 2);
    }
    auto failed = create();
    bad([&] { failed->loadState("damaged", id); }, "bad checksum");
    require(failed->stopped, "do not execute a damaged checkpoint");
    bad([&] { create()->loadState("partial", id); }, "truncated checkpoint");

    Image lab("lab.img");
    Disk floppy(lab, "sleep.delta");
    auto media = inspect(lab);
    Machine bios(8), awake(8);
    bios.boot(lab, floppy, media);
    bios.run(200000);
    bios.type("Lay");
    bios.run(200000);
    floppy.sync();
    bios.saveState("bios.state", id, {});
    awake.boot(lab, floppy, media);
    awake.loadState("bios.state", id);
    require(awake.waiting && awake.screen() == bios.screen(), "BIOS keyboard wait restored");
    awake.type("er");
    awake.run(200000);
    require(awake.screen().find("> Layer") != std::string::npos, "BIOS keyboard continuation");

    Image kernel("direct32.bin");
    auto config = inspect(kernel);
    Disk image(kernel);
    Machine cpu(64), restart(64);
    cpu.boot(kernel, image, config);
    cpu.run(8);
    cpu.saveState("linux.state", id, {});
    restart.boot(kernel, image, config);
    restart.loadState("linux.state", id);
    restart.run(50000);
    require(restart.halted && restart.serial == "LAYER32 OK", "32-bit continuation");
}

void checkGpu() {
    Image image("direct64.bin");
    Disk disk(image);
    Boot b=inspect(image);
    auto boot=[&] {
        auto host=std::make_unique<Machine>(64);
        host->display.configure(320,200);
        host->virtioGpu=true;
        host->boot(image,disk,b);
        return host;
    };
    auto vm=boot();
    constexpr u32 bar=0xd2000000,desc=0x200000,avail=0x201000,used=0x202000;
    constexpr u32 input=0x203000,result=0x204000,a=0x205000,bp=0x210000;
    auto write=[&](u32 off,int bytes,u32 value){vm->linearWrite(bar+off,bytes,value);};
    auto get=[&](u32 off,int bytes){return vm->linearRead(bar+off,bytes);};
    require(vm->gpu().pciRead(0)==0x10501af4 && get(0x308,4)==1,"VirtIO GPU PCI and head count");
    write(20,1,3);
    require((get(4,4)&2)!=0,"GPU reports EDID");
    write(12,4,2);
    write(0,4,1);
    require(get(4,4)==1,"modern only");
    write(8,4,1);write(12,4,1);write(20,1,11);
    write(22,2,0);write(24,2,8);
    write(32,4,desc);write(40,4,avail);write(48,4,used);write(28,2,1);write(20,1,15);
    u16 sequence=0;
    auto submit=[&](u32 op,std::initializer_list<u32> payload,u32 code=0x1100){
        u8* m=vm->ram.data();
        put64(m+desc,input);put32(m+desc+8,24+4*payload.size());put16(m+desc+12,1);put16(m+desc+14,1);
        put64(m+desc+16,result);put32(m+desc+24,1056);put16(m+desc+28,2);
        put32(m+input,op);put32(m+input+4,1);put64(m+input+8,0x123400000000ULL+sequence);
        unsigned i=0;
        for(u32 value:payload)put32(m+input+24+4*i++,value);
        put16(m+avail+2,++sequence);
        write(0x100,2,0);
        require(get(0x200,1)==1 && get(0x200,1)==0 && le16(m+used+2)==sequence &&
                le32(m+result)==code && le64(m+result+8)==le64(m+input+8),"GPU queue + fence "+std::to_string(op));
    };
    submit(0x100,{},0x1101);
    require(le32(vm->ram.data()+result+32)==320 && le32(vm->ram.data()+result+36)==200,"GPU mode");
    submit(0x10a,{1,0},0x1202);
    submit(0x10a,{0,0},0x1104);
    auto edid=vm->ram.data()+result+32;
    u8 check=0;
    for(unsigned i=0;i<128;++i)check+=edid[i];
    require(!check && le32(edid-8)==128 && (edid[56]|(edid[58]>>4)<<8)==320 &&
           (edid[59]|(edid[61]>>4)<<8)==200,"GPU EDID preferred mode");
    submit(0x101,{5,2,320,200});
    submit(0x101,{5,2,320,200},0x1203);
    submit(0x106,{5,1,~0u,~0u,16,0},0x1205);
    submit(0x106,{5,2,a,0,4096,0,bp,0,256000-4096,0});
    put32(vm->ram.data()+a+4092,0x112233);
    put32(vm->ram.data()+bp,0x445566);
    submit(0x105,{0,0,320,200,0,0,5,0});
    submit(0x103,{0,0,320,200,0,5});
    require(le32(vm->display.bytes()+4092)==0x112233 && le32(vm->display.bytes()+4096)==0x445566,
            "GPU scatter pages");
    submit(0x105,{~0u,0,2,1,0,0,5,0},0x1205);
    vm->saveState("gpu.lyr",Bytes(32,7),{});
    vm=boot();vm->loadState("gpu.lyr",Bytes(32,7));
    vm->display.clean();
    put32(vm->ram.data()+bp,0xabcdef);
    submit(0x105,{64,3,1,1,4096,0,5,0});
    require(!vm->display.dirty(),"private transfer before flush");
    submit(0x104,{64,3,1,1,5,0});
    require(vm->display.top()==3 && vm->display.bottom()==4 && le32(vm->display.bytes()+4096)==0xabcdef
        && le32(vm->display.bytes()+4092)==0x112233,"GPU partial damage after restore");
    Bytes mirror(320*200*4,0x77);
    auto stage=[&](bool full=false){return vm->display.stage(mirror.data(),mirror.size(),full);};
    require(vm->display.left()==64 && vm->display.right()==65 &&
            vm->display.stage(mirror.data(),mirror.size()-1,false)==UINT64_MAX &&
            stage()==(64ULL<<48 | 65ULL<<32 | 3ULL<<16 | 4) && !stage() &&
            le32(mirror.data()+4096)==0xabcdef && le32(mirror.data()+4092)==0x77777777 &&
            le32(mirror.data()+4100)==0x77777777,"single-pixel upload, stride and bounds");
    require(stage(true)==(320ULL<<32|200) &&
            !std::memcmp(mirror.data(),vm->display.bytes(),mirror.size()),"restore GL context");
    submit(0x103,{32,2,160,100,0,5});
    require(stage()==(320ULL<<32|200),"scaled scanout");
    submit(0x104,{64,3,1,1,5,0});
    require(stage()==(64ULL<<48|66ULL<<32|2ULL<<16|4) &&
            le32(mirror.data()+4*(65+3*320))==0xabcdef,"scaled dirty rectangle");
    submit(0x103,{0,0,320,200,0,5});
    stage();
    constexpr u32 arrow=0x270000;
    put32(vm->ram.data()+arrow,0xffbcab9a);
    submit(0x101,{7,1,64,64});
    submit(0x106,{7,1,arrow,0,64*64*4,0});
    submit(0x105,{0,0,64,64,0,0,7,0});
    write(22,2,1);write(24,2,8);
    write(32,4,desc+0x800);write(40,4,avail+0x800);write(48,4,used+0x800);write(28,2,1);
    auto point=[&](u16 seq,u32 x,u32 y){
        auto* m=vm->ram.data();
        auto* q=m+desc+0x800;
        put64(q,input+0x800);put32(q+8,56);
        auto* command=m+input+0x800;
        put32(command,seq==1?0x300:0x301);
        put32(command+28,x);put32(command+32,y);put32(command+40,7);
        put16(m+avail+0x802,seq);
        write(0x102,2,1);
        require(get(0x200,1)==1 && le16(m+used+0x802)==seq,"cursor queue");
    };
    point(1,64,3);
    require(stage()==(64ULL<<48 |128ULL<<32|3ULL<<16|67) &&
            (le32(mirror.data()+4096)&0xffffff)==0xbcab9a,"cursor upload");
    point(2,65,4);
    require(stage()==(64ULL<<48|129ULL<<32|3ULL<<16|68) && le32(mirror.data()+4096)==0xabcdef &&
            (le32(mirror.data()+4*(65+4*320))&0xffffff)==0xbcab9a,"cursor erase and move");
    point(3,UINT32_MAX,UINT32_MAX);
    require(stage()==(65ULL<<48|129ULL<<32|4ULL<<16|68) &&
            !le32(mirror.data()+4*(65+4*320)),"offscreen cursor");
    auto clear=[&]{
        require(!vm->gpu().scanning() && stage()==(320ULL<<32|200) &&
                std::all_of(mirror.begin(),mirror.end(),[](u8 v){return !v;}) && !stage(),
                "replace the last scanout once");
    };
    submit(0x103,{0,0,0,0,0,0});
    clear();
    submit(0x103,{0,0,320,200,0,5});
    require(stage()==(320ULL<<32|200) && le32(mirror.data()+4096)==0xabcdef,
            "re-enable with a complete frame");
    submit(0x102,{5,0});
    clear();
    put16(vm->ram.data()+desc+14,0);
    put16(vm->ram.data()+avail+2,++sequence);
    write(0x100,2,0);
    require((get(20,1)&64) && get(0x200,1)==2,"GPU cycle rejected");
    write(20,1,0);
    require(!vm->gpu().scanning() && !get(20,1),"GPU reset");
    std::cout<<"VirtIO GPU EDID, queues, fences, cursor, staging and checkpoint OK\n";

    Image screen("directScreen.bin");
    Disk framebuffer(screen);
    auto output=std::make_unique<Machine>(64);
    output->display.configure(321,201);
    output->translateBlocks=true;
    output->boot(screen,framebuffer,inspect(screen));
    output->run(4500000);
    auto pixel=[&](unsigned x,unsigned y){return le32(output->display.bytes()+4*(y*321+x));};
    require(output->serial=="V" && pixel(0,16)==0xde5949 && pixel(320,16)==0x41ac79 &&
            pixel(0,200)==0x416ed8 && pixel(320,200)==0xf6b948,"VESA scanout orientation and channels");
}

// Optional real-media check for the ARM64 multi-volume preset. The caller
// provides a temporary working directory for the two writable overlays.
void checkAndroidPanel(char** paths) {
    Image kernel(paths[0]), initrd(paths[1]);
    Disk boot(kernel);
    std::array<std::unique_ptr<Image>, 5> images;
    std::array<std::unique_ptr<Disk>, 6> drives{};
    for (unsigned i = 0; i < images.size(); ++i) {
        images[i] = std::make_unique<Image>(paths[i + 2]);
        std::string delta = i == 2 || i == 3 ? "panel" + std::to_string(i) + ".delta" : "";
        drives[i] = std::make_unique<Disk>(*images[i], delta);
    }
    auto vm = std::make_unique<Machine>(2048);
    vm->setCores(1);
    vm->virtioGpu = true;
    vm->display.configure(720, 1280);
    vm->attachVolumes(drives);
    vm->boot(kernel, boot, inspect(kernel), nullptr, false,
             "loglevel=7 printk.devkmsg=on random.trust_bootloader=on androidboot.hardware=ranchu "
             "androidboot.selinux=permissive androidboot.hardwareegl=angle androidboot.hardware.egl=angle "
             "androidboot.hardware.vulkan=pastel androidboot.hardware.gralloc=default "
             "androidboot.opengles.version=196608 androidboot.boot_devices=a000000.virtio_mmio,"
             "a001000.virtio_mmio,a005000.virtio_mmio,a006000.virtio_mmio", &initrd);
    require(vm->serial.find("[Layer] BootAnimation: use built-in final loop") != std::string::npos,
            "Expected matching ARM64 Android 31 system, vendor and graphics pack");
    u64 frames = 0;
    for (unsigned i = 0; i < 120000; ++i) {
        vm->run(1000000);
        require(!vm->stopped && vm->serial.find("Kernel panic") == std::string::npos,
                "ARM64 Android stopped: " + vm->error);
        vm->serial.clear();
        if (frames == vm->gpu().frameCount()) continue;
        frames = vm->gpu().frameCount();
        // A page flip alone also happens with the original all-black frames.
        const auto* rgb = vm->display.bytes();
        unsigned lit = 0;
        for (size_t j = 0; j < 720 * 1280 * 4; j += 4)
            if ((rgb[j] | rgb[j + 1] | rgb[j + 2]) > 10) ++lit;
        if (lit > 1024 && lit < 720 * 1280 / 2) {
            std::cout << "ARM64 Android first visible frame, " << lit << " lit pixels, "
                      << vm->steps << " instructions\n";
            return;
        }
    }
    throw Error("No visible ARM64 Android boot frame in 120 billion instructions");
}

void checkHarmony(){
    Image image("oh.tar");
    auto boot=inspect(image);
    require(boot.openHarmony && boot.longKernel && boot.volumes[5].bytes==4096 &&
            boot.defaultArgs(true).find("ohos")!=std::string::npos,"OpenHarmony boot route");
    Disk readonly(image);
    bad([&]{Machine vm(64);vm.boot(image,readonly,boot);},"bundle without overlay");
    Disk disk(image,"oh.delta");
    auto mount=[&](unsigned i){auto r=boot.volumes[i];return Disk(disk,r.start,r.bytes,i>=3);};
    auto system=mount(1),data=mount(5);
    u8 sector[512]{42};
    bad([&]{system.write(0,sector,512);},"system read-only");
    bad([&]{data.write(4095,sector,2);},"volume boundary");
    data.write(0,sector,512);
    u8 value=0;
    data.read(0,&value,1);
    require(value==42 && !image.read(boot.volumes[5].start,1)[0],"isolated userdata");
    auto make=[&](){
        auto vm=std::make_unique<Machine>(64);
        vm->display.configure(640,480);
        vm->virtioGpu=true;
        vm->boot(image,disk,boot);
        return vm;
    };
    auto one=make();
    one->run(400);
    auto* first=one->ram.data()+0x40000;
    require(le32(first)==1 && !one->halted,"AVX guest: "+one->error+one->status());
    require(le32(first+0x1000+464)==0x13579bdf && le64(first+0x1000+512)==7,"XSAVE reserved area");
    require(le32(first+0x240)==0x01020304 && le32(first+0x250)==0x05060708,"PSHUFB lanes");
    require(le32(first+0x200)==85 && le32(first+0x204)==1 &&
        le32(first+0x210)==221 && le32(first+0x214)==5,"PALIGNR lanes");
    Bytes identity(32,17);
    one->saveState("oh.lyr",identity,{});
    auto two=make();
    two->loadState("oh.lyr",identity);
    for(auto* vm:{one.get(),two.get()}){
        auto* result=vm->ram.data()+0x40000;
        result[4]=1;
        vm->run(300);
        require(vm->halted && le32(result)==2 && le64(result+8)==0xef89abcd,"ANDN and RORX");
        for(int i=0;i<8;i++){
            require(le32(result+0x103+4*i)==(i<4?85u:unsigned(i-3)),"VEX lane math");
            unsigned lo=i<4?unsigned(i+1):0;
            require(le32(result+0x280+4*i)==lo && le32(result+0x2c0+4*i)==lo,"YMM zero upper");
        }
        require(!std::memcmp(result+0x103,result+0x143,32),"YMM restore and resume");
    }
    std::cout<<"OpenHarmony TAR, volume isolation, VEX lanes and XSAVE restore OK\n";
}

void checkSmp() {
    LocalApic ap;
    ap.write(0xf0,0x1ff,0);
    ap.post(0x41);
    ap.post(0x43);
    require(ap.take(true)==0x43 && ap.take(true)<0,"local APIC class priority");
    ap.write(0xb0,0,0);
    require(ap.take(true)==0x41,"local APIC EOI");
    ap.write(0xb0,0,0);
    ap.write(0x3e0,3,0);
    ap.write(0x320,0x200f1,0);
    ap.write(0x380,45,10);
    ap.poll(54);
    require(ap.read(0,0x390,54)==1 && ap.take(false)<0,"local APIC countdown");
    ap.poll(55);
    require(ap.take(true)==0xf1 && ap.deadline==100,"local APIC periodic deadline");
    Image image("directSmp.bin");
    Disk disk(image);
    auto profile=inspect(image);
    auto make=[&](unsigned cpus){
        auto vm=std::make_unique<Machine>(64);
        vm->setCores(cpus);
        vm->boot(image,disk,profile);
        return vm;
    };
    bad([&]{make(0);},"empty topology");
    bad([&]{make(9);},"unsupported topology");
    Bytes identity(32,9);
    for(unsigned cpus:{2u,3u,4u,5u,6u,7u,8u}){
        auto computer=make(cpus);
        computer->run(65000);
        require(computer->online()==cpus && !computer->stopped && !computer->halted,
                "INIT/SIPI startup: "+computer->error+computer->status());
        for(unsigned n=1;n<cpus;++n){
            auto before=computer->steps;
            computer->run(n);
            require(computer->steps==before+n,"SMP overshot small instruction budget");
        }
        computer->saveState("mp.lyr",identity,{});
        auto next=make(cpus);
        next->loadState("mp.lyr",identity);
        require(next->online()==cpus && computer->steps==next->steps,"mp checkpoint");
        bad([&]{make(cpus==2?4:2)->loadState("mp.lyr",identity);},"core mismatch");
        for(auto* vm:{computer.get(),next.get()}){
            vm->run(1500000);
            auto* result=vm->ram.data()+0x40000;
            require(vm->halted && vm->error.empty() && le32(result)==2048*cpus && le32(result+4)==cpus,
                "parallel LOCK counters: "+vm->error+vm->status());
            for(unsigned i=0;i<cpus;++i)
                require(le64(result+8+8*i)==2048,"unique CPU IDs");
        }
    }
    Image locked("directLocks.bin");
    Disk shared(locked);
    auto lockProfile=inspect(locked);
    // Exercise the small-slice path, worker handoff and both JIT modes
    // with the same guest locks and unaligned memory accesses.
    for(unsigned cpus:{2u,3u,4u,8u})for(unsigned mode:{0u,1u,2u,3u}){
        if(mode>=2 && cpus!=2)continue;
        const bool shortSlices=mode==1 || mode==3;
        auto vm=std::make_unique<Machine>(64);
        vm->setCores(cpus);
        vm->translateBlocks=(cpus!=3);
        vm->desktopTurns=mode==2;
        vm->boot(locked,shared,lockProfile);
        if(shortSlices){
            for(unsigned i=0;!vm->stopped && !vm->halted && i<20000 && vm->steps<10000000;++i){
                if(mode==3)vm->desktopTurns=bool(i%2);
                vm->run(i%7==0 ? 32768u*cpus : (i%2==0 ? 1024u*cpus : 507u));
            }
        }else vm->run(10000000);
        auto* result=vm->ram.data()+0x40000;
        const u32 total=2049*cpus, bits=(1u<<cpus)-1;
        require(vm->halted && vm->error.empty() && vm->online()==cpus,
                "locked workload: "+vm->error+vm->status());
        require(le32(result)==total && le32(result+4)==total,"adjacent LOCK updates");
        for(unsigned i=0;i<8;++i)
            require(result[8+i]==(i<cpus?1:0),"locked byte lanes");
        require(le32(result+16)==total && le32(result+20)==total,"CMPXCHG retry and ADC");
        require(le32(result+24)==bits && le32(result+28)==bits && le64(result+32)==0-u64(total),
                "atomic bit ops and sign extension");
        require(!le32(result+40) && le32(result+44)==128*cpus,"XCHG mutual exclusion");
        require(le32(result+63)==3*cpus && le32(result+4095)==cpus,"split bus lock");
#ifdef LAYER_PROFILE
        auto d=vm->dispatchStats;
        auto counters=vm->collectLanes();
        if(mode==2)require(!d.parallel && d.small && !counters.parallelBlocks,"turn-based scheduling");
        require(d.rounds && d.lanes>=d.rounds && d.rounds>=d.parallel+d.small &&
                d.offered>=vm->steps && d.parallelSteps<=vm->steps && d.extended<=d.parallel,
                "invalid slice accounting");
        require(counters.parallelLinks<=counters.parallelBlocks &&
                counters.parallelLinks<=vm->translationStats().nativeLinks &&
                counters.parallelBlocks<=vm->translationStats().entries,
                "invalid concurrent translation counters");
        auto again=vm->collectLanes();
        require(!again.serialize && !again.parallelBlocks && !again.checkpoints,
                "sampling repeated a previous interval");
#endif
    }
    std::cout<<"xAPIC, 2..8-core startup, LOCK and SMP restore OK\n";
}

void checkLab64() {
    Image demo("lab64.img");
    Boot b = inspect(demo);
    require(b.kind == Boot::Kernel && b.longKernel, "64-bit demo header");
    Disk disk(demo);
    Machine vm(79);
    vm.boot(demo, disk, b);
    vm.run(50000);
    require(vm.halted && vm.serial.find("x86-64    /    79 MiB RAM") != std::string::npos, "E820 size");
    for (char c : std::string("add 4294967296 1\r")) {
        vm.type(std::string(1, c));
        vm.run(12000);
        require(vm.halted && vm.error.empty(), "HLT and UART wake");
    }
    require(vm.serial.find("4294967297\r\n") != std::string::npos, "64-bit arithmetic via UART");
    vm.type("add 18446744073709551615 1\recho Layer64\rexit\r");
    vm.run(50000);
    require(vm.stopped && vm.error.empty() && vm.serial.find("64-bit sum") != std::string::npos &&
                    vm.serial.find("\r\nLayer64\r\n") != std::string::npos,
            "overflow, echo and poweroff");
}

void checkInstalled() {
    Image cd("cd.iso");
    Disk install(cd);
    Boot media = inspect(cd);
    Image sample("mbr.img");
    auto bytes = sample.read(0, sample.size());
    {
        File blank("blank.img", "w+b");
        Bytes zeros(bytes.size());
        blank.write(0, zeros.data(), zeros.size());
    }
    Image base("blank.img");
    {
        Machine before(64);
        Disk target(base, "target.delta");
        bad([&] { before.boot(cd, install, media, &target, true); }, "uninstalled disk");
        target.write(0, bytes.data(), bytes.size());
    }
    require(!inspect(base).bootable(), "installation preserves the original blank disk");
    Disk target(base, "target.delta");
    Machine vm(64);
    vm.boot(cd, install, media, &target, true);
    require(vm.linuxBoot, "target disk direct boot");
    const auto* line = reinterpret_cast<const char*>(vm.ram.data() + 0x20000);
    require(std::string(line).ends_with("root=/dev/vda1 rw rootwait"), "target root selection");
    vm.run(50000);
    require(vm.halted && vm.serial == "LAYER64 OK", "reboot installed disk from overlay");
    Machine custom(64);
    custom.boot(cd, install, media, &target, true, "root=LABEL=test quiet");
    line = reinterpret_cast<const char*>(custom.ram.data() + 0x20000);
    require(std::string(line).ends_with("root=LABEL=test quiet"), "custom target boot arguments");
}

void checkLong() {
    for(auto path:{"desktop.qcow2","other.qcow2","oversized.qcow2"}){
        Image base(path);
        auto menu=scan(base);
        auto parsed=menu.select();
        bool desktop=std::string_view(path)=="desktop.qcow2";
        require(parsed.diskLinux() && !parsed.casper && parsed.rootPartition==0 &&
                parsed.ubuntuDesktop==desktop && parsed.initrd.bytes==1024,
                "installed desktop metadata must not break generic disk boot");
        require((menu.description().find("|ubuntu-installed|0|1|")!=std::string::npos)==desktop,
                "installed desktop boot menu");
    }
    for (auto path : {"mbr.img", "ext.img", "disk.qcow2"}) {
        Image base(path);
        Boot parsed = inspect(base);
        require(parsed.longKernel && parsed.diskLinux() && parsed.linuxImage.pieces.size() == 2,
                std::string("partitioned kernel ") + path);
        require(parsed.rootPartition == (std::string(path) == "ext.img" ? 0 : 1), "boot partition index");
        Disk root(base);
        Machine computer(64);
        computer.boot(base, root, parsed);
        computer.run(50000);
        require(computer.halted && computer.serial == "LAYER64 OK", "fragmented disk kernel");
    }
    Image image("direct64.bin");
    Boot b = inspect(image);
    require(b.kind == Boot::Kernel && b.longKernel, "64-bit boot protocol");
    Disk disk(image);
    Machine vm(64);
    bad([&]() { vm.display.configure(0, 600); }, "zero width");
    bad([&]() { vm.display.configure(1920, 1920); }, "pixel budget");
    vm.display.configure(960, 600);
    vm.boot(image, disk, b);
    const auto* info = vm.ram.data() + 0x90000;
    require(info[15] == 0x23 && le16(info + 18) == 960 && le16(info + 20) == 600 &&
                    le32(info + 24) == Display::base && le16(info + 36) == 3840,
            "VESA descriptor");
    const u32 line = Display::base + 3840 * 19;
    vm.linearWrite(line - 2, 4, 0x3322aa66);
    require(vm.display.top() == 18 && vm.display.bottom() == 20 &&
                    vm.linearRead(line - 2, 4) == 0x3322aa66,
            "dirty scanlines");
    vm.display.clean();
    vm.display.write(UINT32_MAX - 3, 8, 0);
    vm.display.write(Display::base + vm.display.length() - 1, 2, 0);
    require(!vm.display.dirty() && vm.display.read(Display::base - 1, 1) == UINT64_MAX, "LFB bounds");
    vm.run(50000);
    require(vm.halted && vm.error.empty() && vm.serial == "LAYER64 OK",
            "64-bit register, paging and SIMD checks: " + vm.error + vm.serial + vm.status());
    Machine small(16);
    bad([&]() { small.boot(image, disk, b); }, "too little Linux RAM");
    Image old("direct32.bin");
    Boot oldBoot = inspect(old);
    require(oldBoot.kind == Boot::Kernel && !oldBoot.longKernel, "32-bit boot protocol");
    Machine legacy(64);
    Disk legacyDisk(old);
    legacy.boot(old, legacyDisk, oldBoot);
    legacy.run(50000);
    require(legacy.halted && legacy.serial == "LAYER32 OK", "32-bit register and SIMD checks");
}

void checkArmInput() {
    for (bool keyboard : {true, false}) {
        VirtInput t;
        Bytes mem(8192);
        const u32 base = Arm64::base;
        t.attachMmio(keyboard, base);
        auto write = [&](u32 a, u32 v) { t.mmioWrite(a, 4, v, mem); };
        auto read = [&](u32 a) { return t.mmioRead(a, 4); };
        require(read(0) == 0x74726976 && read(4) == 2 && read(8) == 18, "MMIO input identification");
        t.mmioWrite(0x100, 1, 0x11, mem);
        t.mmioWrite(0x101, 1, 1, mem);
        require(t.mmioRead(0x102, 1) == (keyboard ? 16 : 42), "separate input capabilities");
        auto setup = [&](u32 start) {
            write(0x70, 0);
            write(0x70, 3);
            write(0x14, 1);
            write(0x24, 1);
            write(0x20, 1);
            write(0x70, 11);
            write(0x30, 0);
            require(read(0x10) == 1 && read(0x34) == 64, "MMIO version and ring capacity");
            write(0x38, 8);
            write(0x80, start);
            write(0x90, base + 2048);
            write(0xa0, base + 3072);
            write(0x44, 1);
            write(0x70, 15);
            require(t.active(), "MMIO input ready");
            for (unsigned i = 0; i < 8; i++) {
                auto* d = mem.data() + 1024 + 16 * i;
                put64(d, base + 4096 + i * 8);
                put32(d + 8, 8);
                put16(d + 12, 2);
                put16(mem.data() + 2052 + 2 * i, i);
            }
            put16(mem.data() + 2050, 8);
        };
        auto press = [&](bool down) {
            if (keyboard)
                t.key(0x148, down, mem);
            else
                t.contact(810, 690, down, mem);
        };
        setup(base + 1024);
        press(true);
        press(false);
        auto* report = mem.data() + 4096;
        require(read(0x60) == 1 && read(0x60) == 1, "MMIO interrupt is level-triggered");
        require(le16(report) == 1 && le16(report + 2) == (keyboard ? 103 : 0x14a) &&
                        le32(report + 4) == 1,
                "MMIO press");
        require(le32(report + (keyboard ? 16 : 32) + 4) == 0 &&
                        le16(mem.data() + 3074) == (keyboard ? 4 : 8),
                "MMIO release");
        if (!keyboard)
            require(le32(report + 12) == 810 && le32(report + 20) == 690, "MMIO coordinates");
        write(0x64, 1);
        require(!read(0x60), "MMIO input ack");
        if (keyboard) {
            // Empty the ring, then paste 1000 shifted characters with the
            // guest stopped. Each character needs 4 EV_KEY/SYN pairs.
            t.key(30, true, mem);
            t.key(30, false, mem);
            require(le16(mem.data() + 3074) == 8, "driver owns keyboard ring");
            for (int n = 0; n < 1000; ++n) {
                t.key(42, true, mem);
                t.key(12 + n % 2, true, mem);
                t.key(12 + n % 2, false, mem);
                t.key(42, false, mem);
            }
            for (int n = 0; n < 1000; ++n) {
                const u16 end = u16(16 + 8 * n);
                put16(mem.data() + 2050, end);
                write(0x50, 0);
                require(le16(mem.data() + 3074) == end, "keyboard backlog drained without loss");
                for (int i = 0; i < 4; ++i) {
                    const auto* ev = report + 16 * i;
                    require(le16(ev) == 1 && le16(ev + 2) == (i == 0 || i == 3 ? 42 : 12 + n % 2) &&
                                    le32(ev + 4) == unsigned(i < 2) && !le64(ev + 8),
                            "preserve modifier and key transitions across refills");
                }
            }
        }
        setup(base - 16);
        press(true);
        require(!t.active() && (read(0x70) & 64), "MMIO below RAM rejected");
        setup(base + 1024);
        put64(mem.data() + 1024, UINT64_MAX);
        press(true);
        require(!t.active(), "MMIO overflow rejected");
    }
}

void checkArm() {
    checkArmInput();
    {
        Image check("armcheck.img");
        Disk disk(check);
        auto cpu = std::make_unique<Machine>(64);
        cpu->display.configure(640, 480);
        cpu->boot(check, disk, inspect(check));
        cpu->run(170);
        require(!cpu->stopped && cpu->ticks > 0 && cpu->ticks < Arm64::hz,
                "ARM64 guest state before RTC alarm");
        cpu->saveState("arm-video.lyr", Bytes(32, 5), {});
        cpu.reset();
        auto copy = std::make_unique<Machine>(64);
        copy->display.configure(640, 480);
        copy->boot(check, disk, inspect(check));
        copy->loadState("arm-video.lyr", Bytes(32, 5));
        copy->run(800);
        require(copy->stopped && copy->error.empty() && copy->serial == "OK",
                "ARM64 SIMD, RTC, GIC timer, atomics, MMU, EL0 faults, ERET and SVC");
        require(copy->display.read(Display::base + 4093, 8) == 0x1122334455667788ULL,
                "ARM64 unaligned framebuffer and resume");
    }
    const Bytes identity(32, 0xa7);
    for (auto file : {"labarm.img", "arm-zboot.iso", "arm-disk.qcow2", "Image.gz", "arm-gzip.iso",
                      "arm-gzip.qcow2"}) {
        Image image(file);
        auto config = inspect(image);
        require(config.kind == Boot::Kernel && config.arm64 && config.longKernel &&
                        config.choices == Boot::Aarch64 && config.description().ends_with("\n4\n4\n0\n0"),
                std::string("ARM64 media detection in ") + file);
        require(config.compressedArm ==
                        (std::string(file) != "labarm.img" && std::string(file) != "arm-disk.qcow2"),
                "raw and compressed ARM64");
        Disk disk(image);
        auto first = std::make_unique<Machine>(93);
        first->cooperative = true;
        first->boot(image, disk, config);
        first->run(10000);
        require(first->halted && !first->stopped &&
                        first->serial.find("EL1  /  93 MiB") != std::string::npos,
                "ARM64 FDT and WFI on PL011");
        first->type("add 429496");
        first->run(10000);
        first->type("7296 1\r");
        first->saveState("arm.lyr", identity, Bytes{4, 8});
        const u64 savedSteps = first->steps;
        first.reset();
        auto second = std::make_unique<Machine>(93);
        second->cooperative = true;
        second->boot(image, disk, config);
        require(second->loadState("arm.lyr", identity) == Bytes{4, 8} && savedSteps == second->steps,
                "ARM64 checkpoint");
        second->type("add 18446744073709551615 1\recho pass\rexit\r");
        second->run(40000);
        require(second->stopped && second->error.empty() &&
                        second->serial.find("\r\n4294967297\r\n") != std::string::npos &&
                        second->serial.find("\r\n0\r\n") != std::string::npos &&
                        second->serial.find("\r\npass\r\n") != std::string::npos,
                "AArch64 arithmetic, input and power off");
        Image x86("direct32.bin");
        Disk normal(x86);
        auto wrong = std::make_unique<Machine>(93);
        wrong->boot(x86, normal, inspect(x86));
        bad([&] { wrong->loadState("arm.lyr", identity); }, "cannot restore ARM64 into i686");
    }
    Image data("data.gz");
    require(!inspect(data).bootable(), "generic gzip is not an ARM64 Image");
    Image gzip("Image.gz");
    auto stream = gzip.read(0, gzip.size());
    require(gzipArmPrefix(stream.data(), stream.size()) && inflateKernel(stream).size() == 4096,
            "standalone compressed Image");
    for (size_t n = 0; n < 16; ++n)
        require(!gzipArmPrefix(stream.data(), n), "short gzip headers");
    stream[stream.size() - 8] ^= 1;
    bad([&] { inflateKernel(stream); }, "reject gzip CRC mismatch after header detection");
    stream[3] = 4;
    put16(stream.data() + 10, UINT16_MAX);
    require(!gzipArmPrefix(stream.data(), stream.size()), "oversized gzip extra data");
    Image corrupt("arm-zboot.iso");
    const auto boot = inspect(corrupt);
    auto wrapped = corrupt.read(boot.linuxImage.start, boot.linuxImage.bytes);
    require(inflateKernel(wrapped).size() == 4096, "gzip kernel size");
    for (unsigned int test : {0u, 1u, 2u, 3u, 4u, 5u}) {
        auto copy = wrapped;
        u32 offset = le32(copy.data() + 8), size = le32(copy.data() + 12);
        switch (test) {
            case 0:
                put32(copy.data() + 8, UINT32_MAX);
                break;
            case 1:
                put32(copy.data() + 12, UINT32_MAX);
                break;
            case 2:
                put32(copy.data() + offset + size - 4, UINT32_MAX);
                break;
            case 3:
                copy[offset + size - 8] ^= 1;
                break;
            case 4:
                copy[offset + 3] |= 0x80;
                break;
            case 5:
                copy.resize(offset + size - 1);
                break;
        }
        bad([&]() { inflateKernel(copy); }, "damaged compressed kernel");
    }
    for (auto name : {"arm-bad-size.img", "arm-bad-start.img", "arm-16k.img", "arm-be.img"}) {
        Image image(name);
        Disk disk(image);
        Machine cpu(64);
        bad([&] { cpu.boot(image, disk, inspect(image)); }, "invalid ARM64 placement or page size");
    }
}

void checkBootMenu() {
    Image live("desktop.iso"), other("other-live.iso"), fake("fake-live.iso");
    auto desktop = inspect(live);
    require(desktop.ubuntuDesktop && desktop.casper && desktop.initrd.bytes == 4 &&
                    desktop.defaultArgs(false) == "boot=casper live-media=/dev/vda noprompt" &&
                    scan(live).description().find("|ubuntu-desktop|") != std::string::npos,
            "recognize Ubuntu Desktop and prepare a live session");
    require(inspect(other).casper && !inspect(other).ubuntuDesktop && !inspect(fake).casper,
            "distinguish other Live systems from unrelated kernel trees");
    for (const char* filename : {"split.img", "split-uuid.img"}) {
        Image image(filename);
        auto menu = scan(image);
        require(menu.entries.size() == 2 && menu.roots == std::vector<int>({1, 16}),
                "both kernels and both ext volumes");
        auto first = menu.select();
        require(first.id == "disk-16-13" && !first.pinned && first.separateBoot &&
                        first.title == "/vmlinuz-6.10" &&
                        first.defaultArgs(true) == "root=/dev/vda1 rw rootwait",
                "natural kernel version order and separate boot partition");
        auto old = menu.select(Boot::Amd64, "disk-16-12");
        require(old.pinned && old.title == "/vmlinuz-6.9" && old.rootPartition == 1,
                "pin an older kernel");
        Disk disk(image);
        require(findDiskLinux(disk, old) && old.pinned && old.id == "disk-16-12",
                "pinned kernel survives merged disk scan");
        Machine vm(64);
        vm.boot(image, disk, old, nullptr, false, old.defaultArgs(false));
        vm.run(50000);
        require(vm.halted && vm.serial == "LAYER64 OK", "execute manual boot");
        bad([&] { menu.select(Boot::Aarch64, old.id); }, "kernel and architecture mismatch");
        bad([&] { menu.select(Boot::Auto, "disk-16-14"); }, "unknown kernel");
        old.id = "disk-16-999";
        bad([&] { findDiskLinux(disk, old); }, "never silently replace a pinned entry");
    }
    Image ambiguous("split-invalid.img");
    require(!inspect(ambiguous).separateBoot && inspect(ambiguous).rootPartition == 16,
            "do not guess when fstab is ambiguous");
    Image optical("choices.iso");
    auto cd = scan(optical);
    require(cd.entries.size() == 3 && cd.select().title == "/boot/vmlinuz-new" &&
                    cd.select().initrd.bytes == 3 && !cd.entries[1].initrd.bytes &&
                    cd.entries[1].title == "/boot/vmlinuz-old",
            "list two same-arch kernels, no cross-pairing");
    auto bios = cd.select(Boot::Auto, "cd-1");
    require(bios.kind == Boot::Optical && bios.pinned && !bios.longKernel,
            "manual El Torito boot on a Linux ISO");
    bad([&] { cd.select(Boot::I386, "cd-1"); }, "BIOS is not a kernel");
    Image badCatalog("bad-catalog.iso");
    require(scan(badCatalog).entries.size() == 2, "malformed BIOS fallback leaves Linux entries");
    for (auto path : {"boot-v0.img", "boot-v1.img", "boot-v3.img", "boot-v4.img", "boot-kernel-gz.img"}) {
        Image img(path);
        Disk disk(img);
        auto b = inspect(img);
        require(b.kind == Boot::Kernel && b.format == "boot.img" && !b.androidX86 &&
                    b.id.starts_with("android-boot-v") && b.defaultArgs(false).empty() &&
                    scan(img).description().find("|android-boot|-1|1|") != std::string::npos &&
                    packageIssue(path).empty() && b.initrd.bytes == 5 &&
                    img.read(b.initrd.start, b.initrd.bytes) == Bytes({'r', 'd', '1', '2', '3'}),
                "boot.img routes the inner kernel and its own aligned ramdisk");
        Machine vm(64);
        vm.boot(img, disk, b);
        if (b.arm64)
            vm.type("exit\r");
        vm.run(50000);
        require(b.arm64 ? vm.stopped && vm.error.empty() && vm.serial.find("EL1  /  64 MiB") != std::string::npos
                        : vm.halted && vm.serial == "LAYER64 OK",
                "boot.img must execute guest code on the selected CPU");
    }
    auto bootLine = [](const char* file, const std::string& args) {
        Image img(file);
        Disk disk(img);
        Machine vm(64);
        vm.boot(img, disk, inspect(img), nullptr, false, args);
        return std::string(reinterpret_cast<const char*>(vm.ram.data() + 0x20000));
    };
    auto gki = bootLine("gki.img", "rdinit=/bin/sh");
    require(gki.find("8250.nr_uarts=1 ") != std::string::npos &&
                    gki.find("ignore_this") == std::string::npos && gki.ends_with("rdinit=/bin/sh") &&
                    bootLine("gki.img", "8250.nr_uarts=0").find("8250.nr_uarts=1") == std::string::npos &&
                    bootLine("not-gki.img", "").find("nr_uarts") == std::string::npos &&
                    bootLine("bad-version.img", "").find("nr_uarts") == std::string::npos,
            "x86-64 GKI gets a serial console unless explicitly overridden");
    Image combo("android-boot.iso"), normal("android-normal.iso");
    Image missing("android-missing.iso"), mismatch("android-mismatch.iso");
    auto selected = inspect(combo);
    require(selected.format == "ISO" && selected.androidX86 && selected.longKernel &&
                    selected.title == "/boot.img" && selected.initrd.bytes == 5 &&
                    combo.read(selected.initrd.start, 5) == Bytes({'r', 'd', '1', '2', '3'}) &&
                    selected.defaultArgs(false).find("DEBUG=1") != std::string::npos &&
                    inspect(normal).title == "/kernel" && inspect(normal).initrd.bytes == 3 &&
                    !inspect(missing).bootable() && !inspect(mismatch).bootable(),
            "Android-x86 boot.img fallback requires a matching architecture and system media");
    Image split("split-boot.iso"), splitAndroid("split-android.iso");
    auto pair = inspect(split);
    require(pair.arm64 && pair.androidBoot && !pair.androidX86 && pair.initrd.bytes == 5 &&
                    split.read(pair.initrd.start, 5) == Bytes({'r', 'd', '1', '2', '3'}) &&
                    inspect(splitAndroid).androidX86 && inspect(splitAndroid).initrd.bytes == 5,
            "boot v4 + init_boot v4 route the matching kernel and generic ramdisk");
    for (auto path : {"split-mixed.iso", "split-wrong.iso", "split-vendor.iso", "split-empty.iso",
                      "split-cut.iso", "split-signed.iso", "split-android-x86.iso"}) {
        Image badPair(path);
        require(!inspect(badPair).bootable(), "unsupported or malformed split Android media");
    }
    Image prefix("boot-prefix.img");
    require(packageIssue("boot-prefix.img").empty() && !inspect(prefix).bootable(),
            "defer size validation during import, reject truncated boot.img on full scan");
    Image udf("udf.iso");
    require(!inspect(udf).bootable() && packageIssue(udf).find("Windows") != std::string::npos &&
                    packageIssue("udf.iso") == packageIssue(udf) && packageIssue("other-udf.iso").empty(),
            "do not boot Windows UDF or infer it from UDF markers alone");
    require(packageIssue("Xiaomi.bin").starts_with("小米") &&
                    packageIssue("Generic.bin").starts_with("Android") &&
                    packageIssue("bad-crc.zip").find("OTA") == std::string::npos &&
                    packageIssue("partition.img").starts_with("Android") &&
                    packageIssue("ota.img").find("OTA") != std::string::npos,
            "distinguish Android partition, verified OTA metadata and generic ZIP");
}

void checkDual() {
    for (auto path : {"dual.iso", "dual.qcow2", "nested.iso", "hybrid.iso"}) {
        Image img(path);
        Disk disk(img);
        for (unsigned target : {Boot::Auto, Boot::I386, Boot::Amd64, Boot::Any64}) {
            auto boot = inspect(img, target);
            bool large = target != Boot::I386;
            require(boot.choices == (Boot::I386 | Boot::Amd64) && boot.kind == Boot::Kernel &&
                            boot.longKernel == large && boot.description().ends_with("\n3\n0\n0"),
                    "dual architecture header");
            auto rd = img.read(boot.initrd.start, boot.initrd.bytes);
            require(std::string(rd.begin(), rd.end()) == (large ? "rd64" : "rd32"), "paired initrd");
            Machine vm(64);
            vm.boot(img, disk, boot);
            vm.run(50000);
            require(vm.halted && vm.serial == (large ? "LAYER64 OK" : "LAYER32 OK"),
                    "selected kernel boot");
        }
    }
    Image many("triple.iso");
    for (unsigned target : {Boot::Auto, Boot::I386, Boot::Amd64, Boot::Aarch64, Boot::Any64}) {
        auto boot = inspect(many, target);
        unsigned selected = target == Boot::Auto || target == Boot::Any64 ? Boot::Amd64 : target;
        require(boot.choices == 7 && boot.architecture() == selected,
                "select one of three Linux architectures");
        auto rd = many.read(boot.initrd.start, boot.initrd.bytes);
        require(std::string(rd.begin(), rd.end()) == (selected == Boot::Aarch64 ? "rdarm"
                                                      : selected == Boot::Amd64 ? "rd64"
                                                                                : "rd32"),
                "triple ISO initramfs pairing");
        Machine vm(64);
        Disk disk(many);
        vm.boot(many, disk, boot);
        if (boot.arm64)
            vm.type("exit\r");
        vm.run(50000);
        require(boot.arm64 ? vm.stopped && vm.error.empty() &&
                                     vm.serial.find("EL1  /  64 MiB") != std::string::npos
                           : vm.halted && vm.serial == (boot.longKernel ? "LAYER64 OK" : "LAYER32 OK"),
                "three guest architectures executed");
    }
    Image mixed("mixed.iso");
    require(inspect(mixed).arm64 && inspect(mixed).choices == 5 && inspect(mixed, Boot::Any64).arm64 &&
                    inspect(mixed, Boot::I386).architecture() == Boot::I386,
            "mixed x86 and ARM default");
    bad([&]() { inspect(mixed, Boot::Amd64); }, "no x86-64 on an ARM64 image");
    Image only("direct32.bin");
    require(inspect(only, Boot::I386).choices == Boot::I386, "single architecture detection");
    bad([&]() { inspect(only, Boot::Any64); }, "reject missing architecture");
    bad([&]() { inspect(only, 7); }, "reject invalid mode");
    auto reason = [](const char* name) {
        Image test(name);
        auto b = inspect(test);
        require(!b.bootable(), "incompatible media rejected");
        return b.detail;
    };
    for (std::string file : {"linux.efi", "linux-no-rd.efi", "linux-arm.efi"}) {
        Image img(file);
        auto b = inspect(img);
        const bool noRd = file == "linux-no-rd.efi";
        require(b.format == "UKI" && b.kind == Boot::Kernel && b.longKernel &&
                        b.arm64 == (file == "linux-arm.efi") &&
                        b.defaultArgs(false).empty() && b.initrd.bytes == (noRd ? 0u : 5u) &&
                        (noRd || img.read(b.initrd.start, 5) == Bytes({'r', 'd', '1', '2', '3'})) &&
                        scan(img).description().find("|uki|-1|") != std::string::npos,
                "unsigned UKI maps exact raw Linux and initrd extents");
        Disk disk(img);
        Machine vm(64);
        vm.boot(img, disk, b);
        if (b.arm64)
            vm.type("exit\r");
        vm.run(50000);
        require(b.arm64 ? vm.stopped && vm.error.empty() && vm.serial.find("EL1  /  64 MiB") != std::string::npos
                        : vm.halted && vm.serial == "LAYER64 OK",
                "UKI executes inner kernel, not the PE entry point");
    }
    auto win = reason("win.iso");
    require(win.find("Windows") != std::string::npos && win.find("x86-64") != std::string::npos,
            "Windows boot media");
    require(reason("nowim.iso").find("Windows") == std::string::npos, "do not trust filenames");
    auto uefi = reason("uefi.iso");
    require(uefi.find("UEFI") != std::string::npos && uefi.find("x86-64") != std::string::npos,
            "EFI architecture");
    require(reason("arm.iso").find("ARM64") != std::string::npos &&
                    reason("arm.img").find("ARM64") != std::string::npos,
            "ARM64 detection");
    require(reason("badpe.iso").find("ARM64") == std::string::npos, "ignore invalid PE offset");
    require(reason("pe.img").find("x86-64") != std::string::npos, "PE architecture");
}

void checkPointer() {
    Pointer p;
    require(!p.report(1, 1, true), "no events before enable");
    p.command(0xff);
    require(p.pop() == 0xfa && p.pop() == 0xaa && p.pop() == 0 && !p.pending(), "reset and self-test");
    for (u8 b : {0x0a, 1, 0x41}) {
        p.command(b);
        require(p.pop() == 0xfa, "acknowledge tablet probe");
    }
    require(p.pop() == 0x0a && p.pop() == 1 && p.pop() == 0x41, "tablet identification");
    p.command(0xf4);
    require(p.pop() == 0xfa && p.mode() == Pointer::Absolute, "enable tablet");
    require(p.report(503, 799, true) && p.report(2048, -1, false), "allow tap");
    for (u8 b : {0x81, 3, 119, 6, 31, 0x80, 15, 127, 0, 0})
        require(p.pending() && b == p.pop(), "absolute axes or button");
    for (int i = 0; i < 2000; i++)
        p.report(i, i, true);
    require(p.report(1, 0, false), "keep space for pointer release");
    int n = 0;
    u8 last = 0;
    while (p.pending()) {
        if (n % 5 == 0)
            last = p.pop();
        else
            p.pop();
        ++n;
    }
    require(n <= 512 && n % 5 == 0 && last == 0x80, "bounded queue with complete packets");
    p.command(0xff);
    while (p.pending())
        p.pop();
    p.command(0xf4);
    require(p.pop() == 0xfa && p.mode() == Pointer::Relative, "PS/2 mouse fallback");
    require(p.report(-10, 4, false) && p.pop() == 0x38 && p.pop() == 246 && p.pop() == 252,
            "relative coordinates");
}

void checkMath() {
    Machine cpu(4);
    for (int a = 0; a < 256; a++)
        for (int b = 0; b < 256; b++) {
            auto add = cpu.alu(0, a, b, 1);
            require(add == u8(a + b) && bool(cpu.flags & CF) == (a + b >= 256), "8-bit add with carry");
            require(bool(cpu.flags & ZF) == (add == 0), "zero flag");
            int sum = int(i8(a)) + int(i8(b));
            require(bool(cpu.flags & OF) == (sum < -128 || sum > 127), "add overflow");
            auto sub = cpu.alu(5, a, b, 1);
            require(sub == u8(a - b) && bool(cpu.flags & CF) == (a < b), "8-bit subtraction");
            int diff = int(i8(a)) - int(i8(b));
            require(bool(cpu.flags & OF) == (diff < -128 || diff > 127), "subtract overflow");
        }
    bad([]() { Machine invalid(3); }, "invalid RAM");
    bad([]() { Machine invalid(Memory::maxMiB + 1); }, "excessive RAM");
    Machine large(1153);
    require(large.ram.size() == 1153ULL * 1024 * 1024 && large.linearRead(0x44000000, 4) == 0,
            "high RAM initially zero");
    large.linearWrite(0x44000000, 4, 0x3754cdef);
    require(large.linearRead(0x44000000, 4) == 0x3754cdef && !large.linearRead(0x4000000, 4),
            "high RAM does not alias low pages");
    Image img("direct64.bin");
    Disk disk(img);
    large.boot(img, disk, inspect(img));
    require(le64(large.ram.data() + 0x2008) == 0x4003 && le64(large.ram.data() + 0x4000) == 0x40000083 &&
                    le64(large.ram.data() + 0x2010) == 0,
            "initial second GiB mapping");
    large.run(50000);
    require(large.halted && large.serial == "LAYER64 OK", "large guest boot");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 9 && std::string_view(argv[1]) == "--android-panel") {
            checkAndroidPanel(argv + 2);
            return 0;
        }
        if(argc==2 && std::string_view(argv[1])=="--graphics"){
            gfx::checkGraphicsTransfers();
            return 0;
        }
        checkMath();
        DecodeTest::strings();
        DecodeTest::compare();
        TranslationTest::run();
        checkPointer();
        std::cout << "Integer flags OK\n";
        for (auto file :
             {"lab.img", "v2.qcow2", "v3.qcow2", "cd.iso", "cd.qcow2", "fixed.qcow2", "compressed.qcow2"})
            bootLab(file);
        std::cout << "IMG, QCOW2, El Torito, VGA and keyboard OK\n";
        checkPrivateTarget();
        checkOverlay();
        checkVirtio();
        std::cout << "Copy-on-write and virtio-blk OK\n";
        checkLong();
        checkLab64();
        checkSmp();
        checkHarmony();
        checkGpu();
        GraphicsTest::cursor();
        checkCheckpoint();
        checkIdleSpeed();
        checkTablet();
        std::cout << "Direct touchscreen, queue bounds and input interrupts OK\n";
        std::cout << "Suspend, restore and damaged records OK\n";
        checkInstalled();
        checkBootMenu();
        std::cout << "Boot menu, split root, ISO alternatives and package checks OK\n";
        checkDual();
        checkArm();
        std::cout << "ARM64 Image, gzip, FDT, arithmetic, UART and checkpoint OK\n";
        std::cout << "Multiple architectures and Linux kernel selection OK\n";
        std::cout << "Direct x86 and x86-64 boot OK\n";
        for (int i = 1; i < argc; i++) {
            try {
                Image invalid(argv[i]);
                auto boot = inspect(invalid);
                require(!boot.bootable(), "unexpectedly accepted " + std::string(argv[i]));
            } catch (const Error&) {}
        }
        std::cout << argc - 1 << " malformed or unsupported inputs rejected\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}

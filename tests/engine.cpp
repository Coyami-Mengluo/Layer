#include "vm.h"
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
struct DecodeTest {
    static void compare() {
        Machine main(4), fast(4);
        LongCpu ref(main, 0, 0), trial(fast, 0, 0);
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
                          0xd3, 0xe8, 0xe9, 0xeb, 0xf6, 0xf7, 0x0f, 0x0f, 0x0f, 0x0f, 0x0f};
        const u8 ext[] = {0x1f, 0x85, 0xb6, 0xb7, 0xbe, 0xbf};
        unsigned checked = 0;
        for (unsigned round = 0; round < 250000; ++round) {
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
            if (!trial.cached()) {
                if (trial.ip != addr || ref.flags != trial.flags)
                    throw std::runtime_error("fallback changed CPU state");
            } else {
                ++checked;
                ref.step();
                if (trial.ip != ref.ip || ref.flags != trial.flags ||
                    std::memcmp(ref.q, trial.q, sizeof(ref.q)))
                    throw std::runtime_error("decoder mismatch at round " + std::to_string(round) +
                                             " op " + std::to_string(op));
            }
            if ((round & 1023) == 0 || round == 249999)
                if (std::memcmp(main.ram.data(), fast.ram.data(), main.ram.size()))
                    throw std::runtime_error("decoder memory mismatch " + std::to_string(round));
        }
        trial.compat32 = true;
        if (trial.cached())
            throw std::runtime_error("compatibility mode reused long decode");
        trial.compat32 = false;
        trial.ip = 0x10ffe;
        if (trial.cached())
            throw std::runtime_error("instruction at page boundary");
        if (checked < 140000)
            throw std::runtime_error("insufficient coverage");
        std::cout << checked << " paired x86-64 instruction checks OK\n";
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
        write(port + 4, 4, offered);
        write(port + 14, 2, 0);
        require(read(port + 12, 2) == 128, "queue length");
        write(port + 8, 4, 1);
        write(port + 18, 1, 7);
        require(read(port + 20, 4) == disk.size() / 512, "capacity");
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
    put16(ram.data() + 2050, 3);
    t.contact(1309, 862, true, ram);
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

void checkDual() {
    for (auto path : {"dual.iso", "dual.qcow2", "nested.iso", "hybrid.iso"}) {
        Image img(path);
        Disk disk(img);
        for (unsigned bits : {0u, 32u, 64u}) {
            auto boot = inspect(img, bits);
            const bool large = bits != 32;
            require(boot.dual && boot.kind == Boot::Kernel && boot.longKernel == large &&
                            boot.description().ends_with("\ndual"),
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
    Image only("direct32.bin");
    require(!inspect(only, 32).dual, "single architecture detection");
    bad([&]() { inspect(only, 64); }, "reject missing architecture");
    bad([&]() { inspect(only, 7); }, "reject invalid mode");
    auto reason = [](const char* name) {
        Image test(name);
        auto b = inspect(test);
        require(!b.bootable(), "incompatible media rejected");
        return b.detail;
    };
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
        checkMath();
        DecodeTest::compare();
        checkPointer();
        std::cout << "Integer flags OK\n";
        for (auto file :
             {"lab.img", "v2.qcow2", "v3.qcow2", "cd.iso", "cd.qcow2", "fixed.qcow2", "compressed.qcow2"})
            bootLab(file);
        std::cout << "IMG, QCOW2, El Torito, VGA and keyboard OK\n";
        checkOverlay();
        checkVirtio();
        std::cout << "Copy-on-write and virtio-blk OK\n";
        checkLong();
        checkLab64();
        checkCheckpoint();
        checkIdleSpeed();
        checkTablet();
        std::cout << "Direct touchscreen, queue bounds and input interrupts OK\n";
        std::cout << "Suspend, restore and damaged records OK\n";
        checkInstalled();
        checkDual();
        std::cout << "Dual Linux media and architecture detection OK\n";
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

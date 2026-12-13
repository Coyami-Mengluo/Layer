#include "vm.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace layer;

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
        checkInstalled();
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

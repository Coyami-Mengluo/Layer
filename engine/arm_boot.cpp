#include "arm64.h"
#include "vm.h"
#include <algorithm>
#include <cstring>

namespace layer {
namespace {
// Flattened device tree version 17. The tree is constructed from the guest
// hardware model, without accepting device nodes or host paths from the image.
struct Tree {
    Bytes structure, names;

    static void be(Bytes& v, u32 a) {
        for (int s = 24; s >= 0; s -= 8)
            v.push_back(u8(a >> s));
    }

    static void pad(Bytes& b) {
        while (b.size() % 4)
            b.push_back(0);
    }

    void open(const std::string& node) {
        be(structure, 1);
        structure.insert(structure.end(), node.begin(), node.end());
        structure.push_back(0);
        pad(structure);
    }

    void close() { be(structure, 2); }

    void data(const std::string& name, const Bytes& raw) {
        be(structure, 3);
        be(structure, u32(raw.size()));
        be(structure, u32(names.size()));
        names.insert(names.end(), name.begin(), name.end());
        names.push_back(0);
        structure.insert(structure.end(), raw.begin(), raw.end());
        pad(structure);
    }

    void text(const std::string& key, const std::string& s, const std::string& extra = {}) {
        Bytes v(s.begin(), s.end());
        v.push_back(0);
        if (!extra.empty()) {
            v.insert(v.end(), extra.begin(), extra.end());
            v.push_back(0);
        }
        data(key, v);
    }

    void cells(const std::string& name, std::initializer_list<u32> cells) {
        Bytes v;
        for (u32 c : cells)
            be(v, c);
        data(name, v);
    }

    void addr(const std::string& name, u64 address) { cells(name, {u32(address >> 32), u32(address)}); }

    Bytes finish() {
        be(structure, 9);
        Bytes out;
        u32 len = 56 + u32(structure.size());
        for (u32 n : {0xd00dfeedu, len + u32(names.size()), 56u, len, 40u, 17u, 16u, 0u,
                      u32(names.size()), u32(structure.size())})
            be(out, n);
        out.resize(56);
        out.insert(out.end(), structure.begin(), structure.end());
        out.insert(out.end(), names.begin(), names.end());
        return out;
    }
};

Bytes deviceTree(u32 memory, u64 rd, size_t bytes, const std::string& args, const Display& display) {
    Tree f;
    f.open("");
    f.text("model", "Layer ARM64");
    f.text("compatible", "layer,a64");
    f.cells("#address-cells", {2});
    f.cells("#size-cells", {2});
    f.cells("interrupt-parent", {1});
    f.open("chosen");
    f.text("bootargs", args);
    f.text("stdout-path", "/serial@9000000");
    if (bytes) {
        f.addr("linux,initrd-start", rd);
        f.addr("linux,initrd-end", rd + bytes);
    }
    if (display.active()) {
        f.cells("#address-cells", {2});
        f.cells("#size-cells", {2});
        f.data("ranges", {});
        f.open("framebuffer@20000000");
        f.text("compatible", "simple-framebuffer");
        f.cells("reg", {0, Arm64::framebuffer, 0, display.length()});
        f.cells("width", {display.width()});
        f.cells("height", {display.height()});
        f.cells("stride", {4 * display.width()});
        f.text("format", "x8r8g8b8");
        f.text("status", "okay");
        f.close();
    }
    f.close();
    f.open("memory@40000000");
    f.text("device_type", "memory");
    f.cells("reg", {0, Arm64::base, 0, memory});
    f.close();
    f.open("cpus");
    f.cells("#address-cells", {1});
    f.cells("#size-cells", {0});
    f.open("cpu@0");
    f.text("device_type", "cpu");
    f.text("compatible", "arm,arm-v8");
    f.cells("reg", {0});
    f.text("enable-method", "psci");
    f.close();
    f.close();
    f.open("psci");
    f.text("compatible", "arm,psci-0.2");
    f.text("method", "hvc");
    f.close();
    f.open("interrupt-controller@8000000");
    f.text("compatible", "arm,gic-400");
    f.cells("#interrupt-cells", {3});
    f.cells("#address-cells", {0});
    f.data("interrupt-controller", {});
    f.cells("phandle", {1});
    f.cells("reg", {0, Arm64::gicBase, 0, 0x10000, 0, Arm64::cpuBase, 0, 0x10000});
    f.close();
    f.open("timer");
    f.text("compatible", "arm,armv8-timer");
    f.cells("interrupts", {1, 13, 0x104, 1, 14, 0x104, 1, 11, 0x104, 1, 10, 0x104});
    f.cells("clock-frequency", {Arm64::hz});
    f.data("always-on", {});
    f.close();
    f.open("uartclk");
    f.text("compatible", "fixed-clock");
    f.cells("#clock-cells", {0});
    f.cells("clock-frequency", {24000000});
    f.cells("phandle", {2});
    f.close();
    f.open("serial@9000000");
    f.text("compatible", "arm,pl011", "arm,primecell");
    f.cells("reg", {0, Arm64::uartBase, 0, 0x1000});
    f.cells("interrupts", {0, 1, 4});
    f.cells("clocks", {2, 2});
    f.text("clock-names", "uartclk", "apb_pclk");
    f.close();
    f.open("rtc@9010000");
    f.text("compatible", "arm,pl031", "arm,primecell");
    f.cells("reg", {0, Arm64::rtcBase, 0, 0x1000});
    f.cells("interrupts", {0, 2, 4});
    f.cells("clocks", {2});
    f.text("clock-names", "apb_pclk");
    f.close();
    static constexpr const char* nodes[] = {"virtio_mmio@a000000", "virtio_mmio@a001000",
                                            "virtio_mmio@a002000", "virtio_mmio@a003000"};
    for (unsigned i = 0; i < (display.active() ? 4u : 2u); i++) {
        f.open(nodes[i]);
        f.text("compatible", "virtio,mmio");
        f.cells("reg", {0, 0xa000000 + 4096 * i, 0, 4096});
        f.cells("interrupts", {0, 16 + i, 4});
        f.data("dma-coherent", {});
        f.close();
    }
    f.close();
    return f.finish();
}
} // namespace

void Arm64::start(const Bytes& image, const Bytes& initrd, const std::string& arguments) {
    if (image.size() < 64 || le32(image.data() + 56) != 0x644d5241)
        throw Error("需要 ARM64 Linux Image");
    u64 flags = le64(image.data() + 24);
    if ((flags & 1) || (flags & 6) > 2)
        throw Error("仅支持小端 4 KiB 内存页的 ARM64 内核");
    const u64 size = std::max<u64>(image.size(), le64(image.data() + 16));
    const u64 offset = le64(image.data() + 16) ? le64(image.data() + 8) : 0x80000;
    // Place the DTB above the kernel in its own 2 MiB region, then the initrd.
    if (offset > 64u * 1024 * 1024 || size > m.ram.size() || arguments.size() > 1600)
        throw Error("ARM64 内核或参数过大");
    u64 start = 0x200000 + offset, tree = (start + size + 0x1fffff) & ~0x1fffffULL, rd = tree + 0x200000;
    if (rd > m.ram.size() || initrd.size() > m.ram.size() - rd)
        throw Error("请增加虚拟机内存");
    std::string cmd = "console=ttyAMA0,115200 earlycon=pl011,0x9000000 nokaslr panic=0 ";
    if (m.display.active()) {
        // tty0 aliases the current VT. Alpine starts its own getty on tty1,
        // so naming tty0 can put two readers on the same keyboard.
        cmd = m.screenFirst ? cmd + "console=tty1 " : "console=tty1 " + cmd;
        keyboard.attachMmio(true, base);
        m.blocks.tablet.attachMmio(false, base);
    }
    auto dt = deviceTree(u32(m.ram.size()), base + rd, initrd.size(), cmd + arguments, m.display);
    if (dt.size() > 0x200000)
        throw Error("设备树过大");
    std::memcpy(m.ram.data() + start, image.data(), image.size());
    std::memcpy(m.ram.data() + tree, dt.data(), dt.size());
    if (!initrd.empty())
        std::memcpy(m.ram.data() + rd, initrd.data(), initrd.size());
    pc = base + start;
    x[0] = base + tree;
    uart[0x30 / 4] = 0x301;
    rtcLoad = u32(m.bootTime);
    scheduleAlarm(false);
    m.linuxBoot = true;
}
} // namespace layer

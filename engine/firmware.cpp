#include "partition.h"
#include "vm.h"
#include <algorithm>
#include <cstdio>
#include <ctime>

namespace layer {
void Machine::setMode(int mode) {
    videoMode = mode;
    store(0x449, 1, mode);
    store(0x44a, 2, 80);
    store(0x44c, 2, 0x1000);
    store(0x484, 1, 24);
    store(0x485, 2, 16);
    store(0x463, 2, 0x3d4);
    store(0x460, 2, 0x0607);
    for (int i = 0; i < 256; i++) {
        static constexpr u32 ega[16] = {0x000000, 0x0000aa, 0x00aa00, 0x00aaaa, 0xaa0000, 0xaa00aa,
                                        0xaa5500, 0xaaaaaa, 0x555555, 0x5555ff, 0x55ff55, 0x55ffff,
                                        0xff5555, 0xff55ff, 0xffff55, 0xffffff};
        palette[i] = 0xff000000u | (i < 16 ? ega[i] : (i * 0x010101u));
    }
    std::memset(ram.data() + 0xa0000, 0, 65536);
    clearScreen();
}

void Machine::clearScreen(u8 attr) {
    for (int i = 0; i < Columns * Rows; i++)
        put16(&ram[0xb8000 + i * 2], 32 | (attr << 8));
    cursorAt(0, 0);
}

void Machine::cursorAt(unsigned x, unsigned y) {
    x = std::min<unsigned>(x, Columns - 1);
    y = std::min<unsigned>(y, Rows - 1);
    cursor = int(y * Columns + x);
    put16(&ram[0x450], x | (y << 8));
    crtc[14] = cursor >> 8;
    crtc[15] = cursor & 255;
}

void Machine::tty(u8 c, u8 attr) {
    auto* ptr = ram.data() + 0xb8000;
    int x = cursor % Columns, y = cursor / Columns;
    if (c == 7)
        return;
    if (c == 8)
        x = std::max(0, x - 1);
    else if (c == 13)
        x = 0;
    else if (c == 10)
        y++;
    else if (c == 9)
        x = (x + 8) & ~7;
    else {
        if (cursor >= 0 && cursor < Rows * Columns) {
            ptr[cursor * 2] = c;
            if (attr != 7 || !ptr[cursor * 2 + 1])
                ptr[cursor * 2 + 1] = attr;
        }
        x++;
    }
    if (x >= Columns) {
        x = 0;
        y++;
    }
    if (y >= Rows) {
        std::memmove(ptr, ptr + 2 * Columns, (Rows - 1) * Columns * 2);
        y = Rows - 1;
        for (int i = y * Columns; i < Rows * Columns; i++)
            put16(ptr + i * 2, 0x0720);
    }
    cursorAt(x, y);
}

std::string Machine::screen() const {
    std::string out;
    for (int y = 0; y < Rows; y++) {
        std::string line;
        for (int x = 0; x < Columns; x++) {
            u8 c = ram[0xb8000 + (y * Columns + x) * 2];
            line += char(c < 32 ? ' ' : c < 127 ? c : '#');
        }
        while (!line.empty() && line.back() == ' ')
            line.pop_back();
        out += line + '\n';
    }
    return out;
}

void Machine::biosVideo() {
    u8 f = get(4, 1), a = get(AX, 1), attr = get(BX, 1);
    switch (f) {
        case 0:
            if (a & 128)
                videoMode = a & 127;
            else
                setMode(a);
            break;
        case 1:
            cursorShown = !(r[CX] & 0x2000);
            store(0x460, 2, r[CX]);
            break;
        case 2:
            cursorAt(get(DX, 1), get(6, 1));
            break;
        case 3:
            set(DX, 2, physical(0x450, 2));
            set(CX, 2, physical(0x460, 2));
            break;
        case 5:
            store(0x462, 1, a);
            break;
        case 6:
        case 7: {
            const int l = get(CX, 1), top = get(5, 1);
            int right = std::min<int>(79, get(DX, 1)), bottom = std::min<int>(24, get(6, 1));
            const int d = f == 6 ? 1 : -1;
            for (int i = 0; i <= bottom - top; i++) {
                int y = d == 1 ? top + i : bottom - i, src = y + d * (a ? a : 25);
                for (int x = l; x <= right; x++) {
                    u16 value = src >= top && src <= bottom ? physical(0xb8000 + (src * 80 + x) * 2, 2)
                                                            : (get(7, 1) << 8) | 32;
                    store(0xb8000 + (80 * y + x) * 2, 2, value);
                }
            }
            break;
        }
        case 8:
            set(AX, 2, physical(0xb8000 + 2 * cursor, 2));
            break;
        case 9:
        case 10:
            for (unsigned i = 0; i < get(CX, 2) && cursor + i < 2000; i++) {
                u32 pos = 0xb8000 + (cursor + i) * 2;
                store(pos, 1, a);
                if (f == 9)
                    store(pos + 1, 1, attr);
            }
            break;
        case 14:
            tty(a);
            break;
        case 15:
            set(AX, 2, 0x5000 | videoMode);
            set(7, 1, 0);
            break;
        case 0x11:
            if (a == 0x30) {
                set(CX, 2, 16);
                set(DX, 1, 24);
                loadSeg(ES, 0xf000);
                set(BP, 2, 0x8000);
            }
            break;
        case 0x12:
            if (attr == 0x10) {
                set(BX, 2, 3);
                set(CX, 2, 0);
            }
            break;
        case 0x13: {
            int old = cursor;
            cursorAt(get(DX, 1), get(6, 1));
            u32 addr = get(BP, 2);
            for (unsigned i = 0; i < get(CX, 2); i++) {
                u8 ch = data(ES, addr++, 1);
                if (a & 2)
                    attr = data(ES, addr++, 1);
                tty(ch, attr);
            }
            if (!(a & 1))
                cursorAt(old % 80, old / 80);
            break;
        }
        case 0x1a:
            set(AX, 1, 0x1a);
            set(BX, 2, 8);
            break;
        case 0x4f:
            set(AX, 2, 0x014f);
            break;
    }
}

void Machine::firmware() {
    for (int i = 0; i < 256; i++) {
        u32 off = 0x100 + i * 4;
        store(i * 4, 4, 0xf0000000 | off);
        store(0xf0000 + off, 4, 0x90cf00f1u | (i << 8));
    }
    std::memcpy(&ram[0xffff5], "01/01/96", 8);
    ram[0xffffe] = 0xfc;
    store(0x400, 2, 0x3f8);
    store(0x410, 2, floppy ? 0x221 : 0x220);
    store(0x413, 2, 639);
    store(0x40e, 2, 0x9fc0);
    ram[0x9fc00] = 1;
    store(0x41a, 2, 0x1e);
    store(0x41c, 2, 0x1e);
    store(0x480, 2, 0x1e);
    store(0x482, 2, 0x3e);
    store(0x475, 1, hard ? 1 : 0);
    u8 params[] = {0xaf, 2, 0x25, 2, 18, 0x1b, 0xff, 0x54, 0xf6, 15, 8};
    std::memcpy(&ram[0xf0600], params, sizeof params);
    store(0x1e * 4, 4, 0xf0000600);
    setMode(3);
    slave.base = 0x70;
    master.mask = 0xf8;
    bootTime = std::time(nullptr);
    updateCalendar();
    biosTicks = u32((u64(bootTime) % 86400) * 1193182 / 65536);
    store(0x46c, 4, biosTicks);
    cmos[10] = 0x26;
    cmos[11] = 2;
    cmos[13] = 128;
    cmos[0x10] = floppy ? 0x40 : 0;
    cmos[0x14] = floppy ? 0x21 : 0x20;
    cmos[0x15] = 128;
    cmos[0x16] = 2;
    auto ext = std::min<size_t>(65535, (ram.size() >> 10) - 1024);
    put16(cmos.data() + 0x17, ext);
    put16(cmos.data() + 0x30, ext);
    if (ram.size() > (16u << 20))
        put16(cmos.data() + 0x34, (ram.size() - (16u << 20)) >> 16);
    nextTick = 65536 * 16;
}

void Machine::biosDisk() {
    u8 f = get(4, 1), drive = get(DX, 1);
    const bool fd = drive == 0, cd = drive == 0xe0;
    Disk* device = fd ? floppy : cd ? optical : drive == 0x80 ? hard : nullptr;
    auto finish = [&](u8 err) {
        set(4, 1, err);
        store(fd ? 0x441 : 0x474, 1, err);
        flag(CF, err != 0);
    };
    if (f == 0) {
        finish(0);
        return;
    }
    if (f == 1) {
        finish(physical(fd ? 0x441 : 0x474, 1));
        return;
    }
    if (!device) {
        finish(1);
        return;
    }
    const u32 unit = cd ? 2048 : 512;
    bool alias = drive == bootDrive && emuCount;
    u64 start = alias ? emuStart : 0;
    u64 count = alias ? emuCount : device->size() / unit;
    unsigned heads = fd ? 2 : 16;
    unsigned spt = fd ? (count == 5760 ? 36 : count == 2400 ? 15 : count <= 1440 ? 9 : 18) : 63;
    unsigned cylinders = unsigned(std::clamp<u64>(count / (spt * heads), 1, 1024));
    switch (f) {
        case 2:
        case 3:
        case 4:
        case 0x42:
        case 0x43:
        case 0x44: {
            u64 sector = 0;
            u32 number = get(AX, 1), addr = seg[ES].base + get(BX, 2);
            if (f >= 0x40) {
                u32 packet = seg[DS].base + get(SI, 2);
                if (physical(packet, 1) < 16) {
                    finish(1);
                    return;
                }
                number = physical(packet + 2, 2);
                addr = physical(packet + 4, 2) + (physical(packet + 6, 2) << 4);
                sector = physical(packet + 8, 4) | (u64(physical(packet + 12, 4)) << 32);
            } else {
                u32 sec = r[CX] & 63, head = get(6, 1), cyl = get(5, 1) | ((r[CX] & 0xc0) << 2);
                if (!sec || sec > spt || head >= heads) {
                    finish(4);
                    return;
                }
                sector = (cyl * heads + head) * spt + sec - 1;
            }
            u32 bytes = number * unit;
            if (!number || number > 128 || sector >= count || number > count - sector ||
                u64(addr) + bytes > ram.size()) {
                finish(4);
                return;
            }
            if ((f & 15) == 3) {
                if (cd || alias) {
                    finish(3);
                    return;
                }
                device->write(start + sector * unit, ram.data() + addr, bytes);
            } else if ((f & 15) == 2)
                device->read(start + sector * unit, ram.data() + addr, bytes);
            finish(0);
            break;
        }
        case 8:
            set(CX, 2, ((cylinders - 1) << 8) | (((cylinders - 1) >> 2) & 0xc0) | spt);
            set(DX, 2, ((heads - 1) << 8) | 1);
            if (fd) {
                set(BX, 1, spt == 18 ? 4 : spt == 15 ? 2 : 3);
                loadSeg(ES, 0xf000);
                set(DI, 2, 0x600);
            }
            finish(0);
            break;
        case 0x15:
            finish(0);
            set(4, 1, fd ? 1 : 3);
            if (!fd) {
                set(CX, 2, count >> 16);
                set(DX, 2, count);
            }
            break;
        case 0x16:
            finish(0);
            break;
        case 0x41:
            if (fd || get(BX, 2) != 0x55aa) {
                finish(1);
                break;
            }
            finish(0);
            set(BX, 2, 0xaa55);
            set(CX, 2, 5);
            set(4, 1, 0x30);
            break;
        case 0x48: {
            u32 at = seg[DS].base + get(SI, 2);
            if (physical(at, 2) < 26) {
                finish(1);
                break;
            }
            store(at, 2, 26);
            store(at + 2, 2, cd ? 0x74 : 2);
            store(at + 4, 4, cylinders);
            store(at + 8, 4, heads);
            store(at + 12, 4, spt);
            store(at + 16, 4, count);
            store(at + 20, 4, count >> 32);
            store(at + 24, 2, unit);
            finish(0);
            break;
        }
        case 0x4b:
            if (cd) {
                u32 a = seg[DS].base + get(SI, 2);
                store(a, 4, 0x00e00013);
                finish(0);
            } else
                finish(1);
            break;
        default:
            finish(1);
            break;
    }
}

void Machine::biosSystem() {
    u8 fn = get(4, 1);
    flag(CF, false);
    if (r[AX] == 0xe820 && r[DX] == 0x534d4150 && r[CX] >= 20 && r[BX] < 3) {
        const u32 i = r[BX], at = seg[ES].base + get(DI, 2);
        u32 base[] = {0, 0x9fc00, 0x100000}, length[] = {0x9fc00, 0x60400, u32(ram.size()) - 0x100000};
        store(at, 4, base[i]);
        store(at + 4, 4, 0);
        store(at + 8, 4, length[i]);
        store(at + 12, 4, 0);
        store(at + 16, 4, i == 1 ? 2 : 1);
        r[AX] = 0x534d4150;
        r[CX] = 20;
        r[BX] = i == 2 ? 0 : i + 1;
        return;
    }
    if (get(AX, 2) == 0xe801) {
        u32 kib = (ram.size() >> 10) - 1024;
        set(AX, 2, std::min(kib, 15360u));
        set(BX, 2, kib > 15360 ? (kib - 15360) / 64 : 0);
        set(CX, 2, r[AX]);
        set(DX, 2, r[BX]);
        return;
    }
    if (fn == 0x88) {
        set(AX, 2, std::min<size_t>(65535, (ram.size() >> 10) - 1024));
        return;
    }
    if (fn == 0x24) {
        set(AX, 2, get(AX, 1) == 2 ? 1 : 0);
        return;
    }
    if (fn == 0x86) {
        ticks += u64((get(CX, 2) << 16) | get(DX, 2)) * 19;
        return;
    }
    if (fn == 0xc0) {
        loadSeg(ES, 0xf000);
        set(BX, 2, 0x680);
        store(0xf0680, 4, 0xfc0008);
        set(4, 1, 0);
        return;
    }
    if (fn == 0x53 && get(AX, 1) == 7 && get(CX, 2) == 3) {
        stopped = true;
        return;
    }
    set(4, 1, 0x86);
    flag(CF, true);
}

void Machine::bios(u8 num) {
    u32 sp = (get(SP, 2) + 4) & 65535;
    u32 prev = data(SS, sp, 2);
    u32 change = CF;
    flags &= ~CF;
    switch (num) {
        case 8:
            if (++biosTicks >= 0x1800b0) {
                biosTicks = 0;
                ram[0x470] = 1;
            }
            store(0x46c, 4, biosTicks);
            master.service &= ~1;
            change = 0;
            break;
        case 9:
            if (!rawKeys.empty())
                rawKeys.pop_front();
            master.service &= ~2;
            change = 0;
            break;
        case 0x10:
            biosVideo();
            change = 0;
            break;
        case 0x11:
            set(AX, 2, physical(0x410, 2));
            break;
        case 0x12:
            set(AX, 2, 639);
            break;
        case 0x13:
            biosDisk();
            break;
        case 0x14:
            set(AX, 2, 0x6000);
            break;
        case 0x15:
            biosSystem();
            break;
        case 0x16: {
            change = 0;
            u8 fn = get(4, 1);
            if (fn == 0 || fn == 0x10) {
                if (biosKeys.empty()) {
                    ip = startIp;
                    waiting = true;
                    return;
                }
                set(AX, 2, biosKeys.front());
                biosKeys.pop_front();
            } else if (fn == 1 || fn == 0x11) {
                change = ZF;
                flag(ZF, biosKeys.empty());
                if (!biosKeys.empty())
                    set(AX, 2, biosKeys.front());
            } else if (fn == 2 || fn == 0x12)
                set(AX, 2, 0);
            else if (fn == 5) {
                if (biosKeys.size() < 64) {
                    biosKeys.push_back(get(CX, 2));
                    set(AX, 1, 0);
                } else
                    set(AX, 1, 1);
            }
            break;
        }
        case 0x18:
            throw Error("磁盘没有可继续执行的启动项");
        case 0x19:
            reboot = true;
            stopped = true;
            break;
        case 0x1a: {
            updateCalendar();
            switch (get(4, 1)) {
                case 0:
                    set(CX, 2, biosTicks >> 16);
                    set(DX, 2, biosTicks);
                    set(AX, 1, ram[0x470]);
                    ram[0x470] = 0;
                    break;
                case 1:
                    biosTicks = (get(CX, 2) << 16) | get(DX, 2);
                    break;
                case 2:
                    set(CX, 2, (bcd(calendar[4]) << 8) | bcd(calendar[2]));
                    set(DX, 2, bcd(calendar[0]) << 8);
                    break;
                case 4:
                    set(CX, 2, (bcd(calendar[0x32]) << 8) | bcd(calendar[9]));
                    set(DX, 2, (bcd(calendar[8]) << 8) | bcd(calendar[7]));
                    break;
                default:
                    flag(CF, true);
                    set(4, 1, 0x81);
            }
            break;
        }
        case 0x1c:
            change = 0;
            break;
        case 0x20:
            stopped = true;
            break;
        case 0x33:
            set(AX, 2, 0);
            break;
        default:
            if (num < 8)
                throw Error("未处理的实模式异常 " + std::to_string(num));
            flag(CF, true);
            break;
    }
    if (change)
        put(SS, sp, 2, (prev & ~change) | (flags & change));
}

void Machine::bootLinux(Disk& image, const Boot& b, const std::string& extra, Image* ext) {
    if (requestedCores > 1 && !b.longKernel && !b.arm64)
        throw Error("多核需要 64 位 Linux 启动项");
    if (b.arm64) {
        if (ram.size() < 64 * 1024 * 1024)
            throw Error("ARM64 Linux 至少需要 64 MiB 内存");
        const u64 bytes = ext ? ext->size() : b.initrd.bytes;
        if (bytes > ram.size() / 2 || bytes > 384 * 1024 * 1024 || b.linuxImage.bytes > 128 * 1024 * 1024)
            throw Error("内核或初始内存盘过大");
        Bytes kernel(b.linuxImage.bytes), rd(bytes);
        readRegion(image, b.linuxImage, 0, kernel.data(), kernel.size());
        if (b.compressedArm)
            kernel = inflateKernel(kernel);
        if (ext)
            ext->read(0, rd.data(), rd.size());
        else if (bytes)
            readRegion(image, b.initrd, 0, rd.data(), rd.size());
        arm = std::make_unique<Arm64>(*this);
        arm->start(kernel, rd, extra);
        return;
    }
    // Common boot_params for the 32-bit and 64-bit direct Linux entry points.
    linuxBoot = true;
    blocks.tablet.attach(display.active());
    if(virtioGpu)blocks.gpu.attach(display,graphics3D);
    if (ram.size() < 64 * 1024 * 1024)
        throw Error("Linux 至少需要 64 MiB 内存");
    constexpr u32 zero = 0x90000, command = 0x20000, tables = 0x500, load = 0x100000;
    Bytes h(1024);
    readRegion(image, b.linuxImage, 0, h.data(), h.size());
    auto* z = ram.data() + zero;
    u32 setup = ((h[0x1f1] ? h[0x1f1] : 4) + 1) * 512;
    if (setup >= b.linuxImage.bytes)
        throw Error("内核数据不完整");
    u32 payload = b.linuxImage.bytes - setup;
    const u32 init = std::max(payload, le16(&h[0x206]) >= 0x20a ? le32(&h[0x260]) : payload);
    u64 initSize = ext ? ext->size() : b.initrd.bytes;
    // Linux boot protocol 2.03+ can restrict the *last* initrd byte even
    // when there is usable RAM above that address.
    u64 lastInitByte = le16(&h[0x206]) >= 0x203 ? le32(&h[0x22c]) : 0;
    if (!lastInitByte)
        lastInitByte = 0x37ffffff;
    u64 limit = initSize ? std::min<u64>(ram.size(), lastInitByte + 1) : ram.size();
    if (initSize > ram.size() / 2 || initSize > limit)
        throw Error("初始内存盘过大");
    u32 initAddr = u32(limit - initSize) & ~4095u;
    if (u64(load) + init + (8 << 20) > initAddr)
        throw Error("请增加虚拟机内存");
    readRegion(image, b.linuxImage, setup, ram.data() + load, payload);
    if (ext)
        ext->read(0, ram.data() + initAddr, initSize);
    else if (initSize)
        readRegion(image, b.initrd, 0, ram.data() + initAddr, initSize);
    std::memcpy(z + 0x1f1, &h[0x1f1], 0x202 + h[0x201] - 0x1f1);
    z[0] = 0;
    z[1] = 0;
    z[6] = 3;
    z[7] = 80;
    z[14] = 25;
    z[15] = 0x22;
    put16(z + 16, 16);
    if (display.active() && !virtioGpu) {
        // Linux boot protocol screen_info: 32-bit VESA linear framebuffer.
        z[0x0f] = 0x23;
        put16(z + 0x12, display.width());
        put16(z + 0x14, display.height());
        put16(z + 0x16, 32);
        put32(z + 0x18, Display::base);
        put32(z + 0x1c, display.length() >> 16);
        put16(z + 0x24, display.width() * 4);
        z[0x26] = z[0x28] = z[0x2a] = z[0x2c] = 8;
        z[0x27] = 16;
        z[0x29] = 8;
        z[0x2b] = 0;
        z[0x2d] = 24;
        put16(z + 0x32, 1);
    }
    put16(z + 2, std::min<size_t>(65535, (ram.size() >> 10) - 1024));
    put32(z + 0x1e0, (ram.size() >> 10) - 1024);
    z[0x210] = 0xff;
    z[0x211] |= 0x80;
    put16(z + 0x224, 0xfe00);
    put32(z + 0x214, load);
    put32(z + 0x218, initSize ? initAddr : 0);
    put32(z + 0x21c, u32(initSize));
    put32(z + 0x228, command);
    std::string cmd =
            "console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 nokaslr noapic ";
    if (requestedCores == 1)
        cmd += "nolapic acpi=off pci=conf1 nosmp ";
    else
        cmd += "acpi=off pci=conf1 ";
    cmd += "clocksource=tsc tsc=reliable no_timer_check random.trust_cpu=off ";
    // Android x86-64 GKI builds may set CONFIG_SERIAL_8250_RUNTIME_UARTS=0.
    // Without a runtime port, early printks appear but PID 1 only sees ttynull.
    // Inspect the bounded release field, never copy image text into arguments.
    const u32 version = 0x200u + le16(h.data() + 0x20e);
    if (b.longKernel && version >= 0x220 && version < setup &&
        extra.find("8250.nr_uarts=") == std::string::npos &&
        extra.find("8250_core.nr_uarts=") == std::string::npos) {
        Bytes value(std::min(96u, setup - version));
        readRegion(image, b.linuxImage, version, value.data(), value.size());
        auto end = std::find_if(value.begin(), value.end(), [](u8 c) { return c <= ' '; });
        std::string release(value.begin(), end);
        auto tag = release.find("-android");
        if (tag != std::string::npos && tag > 0 && release.find_first_not_of("0123456789.") == tag &&
            tag + 8 < release.size() && release[tag + 8] >= '0' && release[tag + 8] <= '9')
            cmd += "8250.nr_uarts=1 ";
    }
    if (display.active() && !b.openHarmony) {
        const char* output = b.alpine ? "console=tty1 " : "console=tty0 ";
        cmd = screenFirst ? cmd + output : output + cmd;
    }
    cmd += extra;
    if (cmd.size() > 2047)
        throw Error("内核参数过长");
    std::memcpy(&ram[command], cmd.c_str(), cmd.size() + 1);
    z[0x1e8] = 3;
    auto e820 = [&](int i, u32 from, u32 len, u32 type) {
        u8* entry = z + 0x2d0 + i * 20;
        put64(entry, from);
        put64(entry + 8, len);
        put32(entry + 16, type);
    };
    e820(0, 0, 0x9fc00, 1);
    e820(1, 0x9fc00, 0x60400, 2);
    e820(2, load, u32(ram.size()) - load, 1);
    put64(&ram[tables + 16], 0x00cf9b000000ffffULL);
    put64(&ram[tables + 24], 0x00cf93000000ffffULL);
    gdtr = {tables, 31};
    cr0 = 0x11;
    flags = 2;
    for (int i = ES; i <= GS; i++)
        loadSeg(i, i == CS ? 0x10 : 0x18);
    r[SI] = zero;
    r[SP] = 0x8fff0;
    ip = load;
    if (b.longKernel)
        // A separate /boot requires udev to enumerate the virtio disk
        // before the mount timeout. Keep the previous Android rate.
        longCpu = std::make_unique<LongCpu>(*this, load + 0x200, zero,
                                            b.androidX86 || b.openHarmony ? 63u
                                            : (b.separateBoot || b.casper || b.ubuntuDesktop) ? LongCpu::liveTickMask
                                                                           : 0u);
    if (requestedCores > 1)
        cluster = std::make_unique<CpuCluster>(*this, requestedCores);
    master.mask = slave.mask = 0xff;
}

void Machine::boot(Image&, Disk& disk, const Boot& b, Disk* destination, bool fromHard,
                   const std::string& cmdline, Image* externalInitrd) {
    if (!b.bootable())
        throw Error(b.detail);
    hard = destination;
    if (b.kind == Boot::Floppy)
        floppy = &disk;
    if (b.kind == Boot::Hard)
        hard = &disk;
    if (b.kind == Boot::Optical || b.kind == Boot::Kernel)
        optical = &disk;
    if (b.emulation) {
        emuStart = b.sector;
        emuCount = b.sectors;
        if (b.emulation == 4)
            hard = &disk;
        else
            floppy = &disk;
    }
    firmware();
    if (fromHard && (!hard || hard == &disk))
        throw Error("找不到安装目标盘");
    if (fromHard) {
        // An installer may have written a new partition table, kernel and
        // initramfs entirely into the overlay. Inspect that merged view and
        // expose it as vda after the installation medium has been ejected.
        Boot installed;
        if (findDiskLinux(*hard, installed)) {
            blocks.attach(hard, nullptr, hard->writable());
            const auto args = cmdline.empty() ? installed.defaultArgs(hard->writable()) : cmdline;
            bootLinux(*hard, installed, args, externalInitrd);
            return;
        }
    }
    if (!fromHard && b.kind == Boot::Kernel) {
        if (b.openHarmony || b.huaweiUpdate) {
            if (b.openHarmony && !b.arm64 && !disk.writable())
                throw Error("OpenHarmony 需要独立的差分盘，请指定 --delta");
            if (destination || (b.openHarmony && !b.arm64 && externalInitrd))
                throw Error("OpenHarmony 已包含系统盘和初始内存盘");
            for (unsigned i = 0; i < bundled.size(); ++i) {
                const auto& r = b.volumes[i];
                if (r.bytes)
                    bundled[i] = std::make_unique<Disk>(disk, r.start, r.bytes, disk.writable() && i >= 3);
                else
                    bundled[i].reset();
            }
            blocks.attach(bundled);
            auto base = b.defaultArgs(disk.writable());
            if (!cmdline.empty() && cmdline != base)
                base += " " + cmdline;
            bootLinux(disk, b, base, externalInitrd);
            return;
        }
        const bool direct = b.format == "bzImage" || b.format == "Image" ||
                            b.format == "boot.img" || b.format == "UKI";
        if (!(direct && blocks.hasAny()))
            blocks.attach(direct ? nullptr : &disk, destination, b.diskLinux() && disk.writable());
        if (b.diskLinux()) {
            Boot now = b;
            if (!findDiskLinux(disk, now))
                throw Error("硬盘上未找到可用的 Linux 内核");
            if (now.longKernel != b.longKernel || now.arm64 != b.arm64)
                throw Error("硬盘内核架构已改变");
            bootLinux(disk, now, cmdline, externalInitrd);
        } else
            bootLinux(disk, b, cmdline, externalInitrd);
        return;
    }
    if (requestedCores > 1)
        throw Error("BIOS 启动目前限单核");
    u32 addr = fromHard ? 0x7c00 : b.segment * 16;
    if (fromHard) {
        hard->read(0, &ram[addr], 512);
        if (le16(&ram[addr + 510]) != 0xaa55)
            throw Error("目标盘还没有系统");
    } else
        disk.read(b.sector, &ram[addr], u32(b.count) * 512);
    bootDrive = (fromHard || b.kind == Boot::Hard || b.emulation == 4) ? 0x80
                : (b.kind == Boot::Floppy || b.emulation)              ? 0
                                                                       : 0xe0;
    if (fromHard)
        emuCount = 0;
    if (addr <= 65535)
        ip = addr;
    else {
        loadSeg(CS, b.segment);
        ip = 0;
    }
    r[DX] = bootDrive;
    r[SP] = 0x7c00;
    flags = IF | 2;
}
} // namespace layer

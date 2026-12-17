#include "vm.h"
#include <ctime>

namespace layer {
u64 Machine::ioRead(u32 addr, int n) const {
    if (blocks.gpu.mapped(addr))
        return blocks.gpu.load(addr,n);
    if (blocks.tablet.mapped(addr))
        return blocks.tablet.load(addr, n);
    return display.read(addr, n);
}

void Machine::ioWrite(u32 addr, int n, u64 value) {
    if (blocks.gpu.mapped(addr)) {
        ++codeWindow;
        blocks.gpu.store(addr,n,value,ram);
        if (blocks.gpu.irq()>=0) irq(blocks.gpu.irq());
        return;
    }
    auto& tablet = blocks.tablet;
    if (!tablet.mapped(addr)) {
        if (!blocks.gpu.scanning()) display.write(addr, n, value);
        return;
    }
    ++codeWindow;
    tablet.store(addr, n, value, ram);
    if (tablet.irq() >= 0)
        irq(tablet.irq());
}

void Machine::contact(int x, int y, bool down) {
    if (directTouch()) {
        if (arm) arm->beforeDma();
        else ++codeWindow;
        auto& tablet = blocks.tablet;
        tablet.contact(x, y, down, ram);
        if (!arm && tablet.irq() >= 0)
            irq(tablet.irq());
    } else if (!arm) {
        pointer.report(x, y, down);
    }
}

void Machine::updateCalendar() {
    // Seed the guest RTC from UTC once, then advance it using the virtual PIT.
    u64 elapsed = ticks / 19090912;
    if (elapsed == lastRtc)
        return;
    lastRtc = elapsed;
    std::time_t now = std::time_t(bootTime + elapsed);
    std::tm t{};
#ifdef _WIN32
    if (gmtime_s(&t, &now))
        return;
#else
    if (!gmtime_r(&now, &t))
        return;
#endif
    calendar[0] = t.tm_sec;
    calendar[2] = t.tm_min;
    calendar[4] = t.tm_hour;
    calendar[6] = t.tm_wday + 1;
    calendar[7] = t.tm_mday;
    calendar[8] = t.tm_mon + 1;
    calendar[9] = (t.tm_year + 1900) % 100;
    calendar[0x32] = (t.tm_year + 1900) / 100;
}

int Pic::take(bool commit) {
    for (int i = 0; i < 8; i++) {
        if (service & (1 << i))
            break;
        if (pending & ~mask & (1 << i)) {
            if (commit) {
                pending &= ~(1 << i);
                if (!automatic)
                    service |= 1 << i;
            }
            return i;
        }
    }
    return -1;
}

void Pic::out(bool data, u8 v) {
    if (data) {
        if (!stage)
            mask = v;
        else if (stage == 1) {
            base = v & 0xf8;
            stage = single ? (icw4 ? 3 : 0) : 2;
        } else if (stage == 2)
            stage = icw4 ? 3 : 0;
        else {
            stage = 0;
            automatic = v & 2;
        }
    } else if (v & 16) {
        stage = 1;
        icw4 = v & 1;
        single = v & 2;
        mask = service = pending = 0;
        automatic = false;
    } else if (v & 8) {
        if (v & 2)
            readISR = v & 1;
    } else if (v & 32) {
        if (v & 64)
            service &= ~(1 << (v & 7));
        else
            service &= service - 1;
    }
}

void Machine::irq(int n) {
    if(cluster)cluster->reschedule();
    if (n < 8)
        master.pending |= 1 << n;
    else {
        slave.pending |= 1 << (n - 8);
        if (slave.take(false) >= 0)
            master.pending |= 4;
    }
}

void Machine::serviceIRQ() {
    int i = master.take(true);
    if (i < 0)
        return;
    if (i == 2) {
        int s = slave.take(true);
        interrupt(slave.base + (s < 0 ? 7 : s));
    } else
        interrupt(master.base + i);
}

void Machine::appendSerial(u8 c) {
    if (serial.size() >= 131072)
        serial.erase(0, 32768);
    serial += char(c);
}

void Machine::serialEvent() {
    if ((serialRegs[1] & 1 && !comIn.empty()) || (serialRegs[1] & 2 && txInterrupt))
        irq(4);
}

bool Machine::key(int scan, int ascii, bool down) {
    if (stopped)
        return false;
    if (down)
        waiting = false;
    if (arm) {
        if (down && ascii > 0)
            arm->type(std::string(1, char(ascii)));
        return true;
    }
    if (linuxBoot) {
        if (down && ascii > 0 && comIn.size() < 4096) {
            comIn.push_back(u8(ascii));
            serialEvent();
        }
        return true;
    }
    if (down && biosKeys.size() < 128 && scan != 42 && scan != 54 && scan != 29 && scan != 56)
        biosKeys.push_back(u16((scan & 255) << 8) | (ascii & 255));
    keyboard(scan, down);
    return true;
}

// Screen input is distinct from the serial port. x86 uses i8042 set 1
// codes. The ARM board translates them to virtio keyboard events.
void Machine::keyboard(int scan, bool down) {
    if (arm) {
        if (!stopped)
            arm->key(scan, down);
        return;
    }
    if (!(scan & 127) || stopped || rawKeys.size() >= 4094)
        return;
    if (scan & 0x100)
        rawKeys.push_back(0xe0);
    rawKeys.push_back((scan & 127) | (down ? 0 : 128));
    if (kbdControl & 1)
        irq(1);
}

void Machine::type(const std::string& text) {
    static constexpr char keys[] = "__1234567890-=\b\tqwertyuiop[]\r_asdfghjkl;'\x60_\\zxcvbnm,./___ ";
    for (unsigned char c : text) {
        if (c == '\n')
            c = '\r';
        int s = 0;
        for (int i = 2; i < int(sizeof(keys)) - 1; i++)
            if (keys[i] == std::tolower(c) && c != '_') {
                s = i;
                break;
            }
        key(s, c);
        key(s, c, false);
    }
}

u32 Machine::pitCounter() const {
    u64 elapsed = (ticks - pitStart) / 16;
    if (pitMode == 0 || pitMode == 1)
        return elapsed >= pitReload ? 0 : pitReload - u32(elapsed);
    return pitReload - u32(elapsed % pitReload);
}

void Machine::clocks() {
    if(blocks.gpu.busy()){
        if(blocks.gpu.poll(ram)){
            ++codeWindow;
            if(blocks.gpu.irq()>=0)irq(blocks.gpu.irq());
        }
    }
    if (ticks >= nextTick) {
        irq(0);
        if (pitMode == 2 || pitMode == 3)
            nextTick = ticks + u64(pitReload) * 16;
        else
            nextTick = UINT64_MAX;
    }
    if (slave.take(false) >= 0)
        master.pending |= 4;
    if (!rawKeys.empty() && (kbdControl & 1))
        irq(1);
    if (rawKeys.empty() && pointer.pending() && (kbdControl & 2))
        irq(12);
    if (!comIn.empty())
        serialEvent();
    if ((cmos[11] & 64) && !(ticks & 0x3fff)) {
        cmos[12] = 0xc0;
        irq(8);
    }
}

u32 Machine::input(u16 port, int n) {
    u32 v = 0;
    if (linuxBoot && blocks.input(port, n, v))
        return v;
    switch (port) {
        case 0x20:
            return master.readISR ? master.service : master.pending;
        case 0x21:
            return master.mask;
        case 0xa0:
            return slave.readISR ? slave.service : slave.pending;
        case 0xa1:
            return slave.mask;
        case 0x40: {
            v = pitLatched ? pitLatch : pitCounter();
            if (pitAccess == 2 || pitReadHigh)
                v >>= 8;
            if (pitAccess == 3)
                pitReadHigh = !pitReadHigh;
            if (!pitReadHigh)
                pitLatched = false;
            return v & 255;
        }
        case 0x42:
            return u8(0 - (ticks / 16));
        case 0x60:
            if (rawKeys.empty())
                return pointer.pop();
            v = rawKeys.front();
            rawKeys.pop_front();
            return v;
        case 0x61:
            return (port61 & 0x0f) | ((ticks >> 4) & 16) | ((ticks / 16 >= pitTemp) ? 32 : 0);
        case 0x64:
            return !rawKeys.empty() ? 0x15 : pointer.pending() ? 0x35 : 0x14;
        case 0x70:
            return cmosIndex;
        case 0x71: {
            v = cmos[cmosIndex];
            if ((cmosIndex <= 9 && (!(cmosIndex & 1) || cmosIndex >= 6)) || cmosIndex == 0x32) {
                updateCalendar();
                v = calendar[cmosIndex];
                if (!(cmos[11] & 4))
                    v = bcd(u8(v));
            }
            if (cmosIndex == 10 && ticks % 19090912 < 6000)
                v |= 128;
            if (cmosIndex == 12)
                cmos[12] = 0;
            return v;
        }
        case 0x80:
            return 0;
        case 0x92:
            return 2;
        case 0x1f0:
            return ataRead(n);
        case 0x1f1:
            return ata.error;
        case 0x1f2:
            return ata.count;
        case 0x1f3:
            return ata.sector;
        case 0x1f4:
            return ata.cylLow;
        case 0x1f5:
            return ata.cylHigh;
        case 0x1f6:
            return ata.head;
        case 0x1f7:
        case 0x3f6:
            return hard && !(ata.head & 16) ? ata.status : 0;
        case 0x3c1:
            return 0;
        case 0x3c9: {
            u32 chan = (palette[dacIndex] >> (16 - 8 * dacChannel)) & 255;
            if (++dacChannel == 3) {
                dacChannel = 0;
                ++dacIndex;
            }
            return chan >> 2;
        }
        case 0x3cc:
            return 0x67;
        case 0x3d4:
            return crtcIndex;
        case 0x3d5:
            return crtc[crtcIndex];
        case 0x3da:
            return ((steps >> 6) & 1) | ((steps >> 10) & 8);
        case 0x3f8:
            if (serialRegs[3] & 128)
                return divisor[0];
            if (!comIn.empty()) {
                v = comIn.front();
                comIn.pop_front();
                serialEvent();
            }
            return v;
        case 0x3f9:
            return (serialRegs[3] & 128) ? divisor[1] : serialRegs[1];
        case 0x3fa:
            v = (serialRegs[2] & 1) ? 0xc0 : 0;
            if ((serialRegs[1] & 1) && !comIn.empty())
                return v | 4;
            if ((serialRegs[1] & 2) && txInterrupt) {
                txInterrupt = false;
                return v | 2;
            }
            return v | 1;
        case 0x3fb:
        case 0x3fc:
        case 0x3ff:
            return serialRegs[port & 7];
        case 0x3fd:
            return comIn.empty() ? 0x60 : 0x61;
        case 0x3fe: {
            auto m = serialRegs[4];
            return m & 16 ? ((m & 2) << 3) | ((m & 1) << 5) | ((m & 12) << 4) : 0xb0;
        }
        case 0xcf8:
            return 0;
        default:
            return mask(n);
    }
}

void Machine::output(u16 port, u32 value, int n) {
    int line;
    if(linuxBoot)++codeWindow;
    if (linuxBoot && blocks.output(port, n, value, line, ram)) {
        if (line >= 0)
            irq(line);
        return;
    }
    u8 v = value;
    switch (port) {
        case 0x20:
        case 0x21:
            master.out(port & 1, v);
            break;
        case 0xa0:
        case 0xa1:
            slave.out(port & 1, v);
            break;
        case 0x40:
            if (pitAccess == 3 && !pitHigh) {
                pitTemp = v;
                pitHigh = true;
                break;
            }
            pitReload = pitAccess == 3 ? pitTemp | (u32(v) << 8) : pitAccess == 2 ? u32(v) << 8 : v;
            if (!pitReload)
                pitReload = 65536;
            pitHigh = pitReadHigh = pitLatched = false;
            pitStart = ticks;
            nextTick = ticks + pitReload * 16;
            break;
        case 0x42:
            pitTemp = (pitTemp >> 8) | (u32(v) << 8);
            break;
        case 0x43:
            if ((v >> 6) == 0) {
                if (v & 48) {
                    pitAccess = (v >> 4) & 3;
                    pitMode = (v >> 1) & 7;
                    if (pitMode >= 6)
                        pitMode -= 4;
                    pitHigh = pitReadHigh = pitLatched = false;
                } else if (!pitLatched) {
                    pitLatched = true;
                    pitLatch = pitCounter();
                    pitReadHigh = false;
                }
            }
            break;
        case 0x60:
            if (keyboardCommand == 0x60)
                kbdControl = v;
            else if (display.active() && keyboardCommand == 0xd3)
                pointer.loopback(v);
            else if (display.active() && keyboardCommand == 0xd4)
                pointer.command(v);
            else if (keyboardCommand != 0xd1 && rawKeys.size() < 128) {
                rawKeys.push_back(0xfa);
                if (v == 0xff)
                    rawKeys.push_back(0xaa);
            }
            keyboardCommand = 0;
            break;
        case 0x61:
            port61 = v;
            break;
        case 0x64:
            keyboardCommand = v;
            if (display.active()) {
                if (v == 0xa7)
                    kbdControl |= 32;
                if (v == 0xa8)
                    kbdControl &= ~32;
            }
            if (v == 0xfe) {
                stopped = true;
                reboot = true;
            }
            if (rawKeys.size() < 128) {
                if (v == 0x20)
                    rawKeys.push_back(kbdControl);
                if (v == 0xaa)
                    rawKeys.push_back(0x55);
                if (v == 0xab || v == 0xa9)
                    rawKeys.push_back(0);
                if (v == 0xd0)
                    rawKeys.push_back(3);
            }
            break;
        case 0x70:
            cmosIndex = v & 127;
            break;
        case 0x71:
            cmos[cmosIndex] = v;
            break;
        case 0x92:
            if (v & 1) {
                stopped = true;
                reboot = true;
            }
            break;
        case 0xe9:
            appendSerial(v);
            break;
        case 0x1f0:
            ataWrite(value, n);
            break;
        case 0x1f1:
            ata.feature = v;
            break;
        case 0x1f2:
            ata.count = v;
            break;
        case 0x1f3:
            ata.sector = v;
            break;
        case 0x1f4:
            ata.cylLow = v;
            break;
        case 0x1f5:
            ata.cylHigh = v;
            break;
        case 0x1f6:
            ata.head = v;
            break;
        case 0x1f7:
            ataCommand(v);
            break;
        case 0x3f6:
            if (v & 4)
                ata = {};
            ata.control = v;
            break;
        case 0x3c7:
        case 0x3c8:
            dacIndex = v;
            dacChannel = 0;
            break;
        case 0x3c9: {
            u32 shift = 16 - 8 * dacChannel, x = v & 63;
            palette[dacIndex] = (palette[dacIndex] & ~(255u << shift)) | (((x << 2) | (x >> 4)) << shift);
            if (++dacChannel == 3) {
                dacChannel = 0;
                ++dacIndex;
            }
            break;
        }
        case 0x3d4:
            crtcIndex = v;
            if (n == 1)
                break;
            v = value >> 8;
            [[fallthrough]];
        case 0x3d5:
            crtc[crtcIndex] = v;
            if (crtcIndex == 14 || crtcIndex == 15)
                cursor = ((crtc[14] << 8) | crtc[15]) % 2000;
            if (crtcIndex == 10)
                cursorShown = !(v & 32);
            break;
        case 0x3f8:
        case 0x3f9:
            if (serialRegs[3] & 128)
                divisor[port & 1] = v;
            else {
                if (port == 0x3f8) {
                    if (serialRegs[4] & 16) {
                        if (comIn.size() < 4096)
                            comIn.push_back(v);
                    } else
                        appendSerial(v);
                } else
                    serialRegs[1] = v & 15;
                txInterrupt = true;
                serialEvent();
            }
            break;
        case 0x3fa:
        case 0x3fb:
        case 0x3fc:
        case 0x3ff:
            serialRegs[port & 7] = v;
            break;
        case 0x604:
            if (value == 0x2000)
                stopped = true;
            break;
    }
}

void Machine::ataInterrupt() {
    if (!(ata.control & 2))
        irq(14);
}

void Machine::ataCommand(u8 cmd) {
    ata.command = cmd;
    ata.error = 0;
    ata.status = 0x50;
    ata.pos = 0;
    ata.left = 0;
    if (!hard || (ata.head & 16)) {
        ata.status = 0;
        return;
    }
    if (cmd == 0xec) {
        ata.data.fill(0);
        auto* d = ata.data.data();
        u32 sectors = u32(std::min<u64>(hard->size() / 512, 0x0fffffff));
        put16(d, 0x40);
        put16(d + 2, std::min<u32>(sectors / (16 * 63), 16383));
        put16(d + 6, 16);
        put16(d + 12, 63);
        put16(d + 98, 512);
        put32(d + 120, sectors);
        put16(d + 160, 0x3e);
        for (int i = 54; i < 94; i++)
            d[i] = ' ';
        const char name[] = "Layer IDE";
        for (unsigned i = 0; i < sizeof(name) - 1; i++)
            d[54 + (i ^ 1)] = name[i];
        ata.status |= 8;
        ata.left = 1;
        ataInterrupt();
        return;
    }
    if (cmd == 0x20 || cmd == 0x21 || cmd == 0x30 || cmd == 0x31) {
        u32 cyl = (u32(ata.cylHigh) << 8) | ata.cylLow;
        ata.lba = (ata.head & 64) ? ((u32(ata.head & 15) << 24) | (cyl << 8) | ata.sector)
                                  : ((cyl * 16 + (ata.head & 15)) * 63 + ata.sector - 1);
        ata.left = ata.count ? ata.count : 256;
        ataNext();
        return;
    }
    if (cmd == 0xe7 || cmd == 0xea)
        hard->flush();
    else if (cmd != 0xef && cmd != 0x91 && cmd != 0x10 && cmd != 0x40) {
        ata.status |= 1;
        ata.error = 4;
    }
    ataInterrupt();
}

void Machine::ataNext() {
    ata.pos = 0;
    if (!hard || ata.lba >= hard->size() / 512) {
        ata.error = 16;
        ata.status = 0x51;
        ata.left = 0;
        ataInterrupt();
        return;
    }
    ata.status = 0x58;
    if ((ata.command & 0xfe) == 0x20) {
        hard->read(ata.lba * 512, ata.data.data(), 512);
        ataInterrupt();
    }
}

u32 Machine::ataRead(int n) {
    if (!(ata.status & 8) || !ata.left || ata.pos + n > 512 || (ata.command & 0xfe) == 0x30)
        return mask(n);
    u32 v = 0;
    std::memcpy(&v, &ata.data[ata.pos], n);
    ata.pos += n;
    if (ata.pos == 512) {
        ++ata.lba;
        ata.count = --ata.left;
        if (ata.left)
            ataNext();
        else
            ata.status = 0x50;
    }
    return v;
}

void Machine::ataWrite(u32 value, int n) {
    if (!hard || !(ata.status & 8) || !ata.left || ata.pos + n > 512 || (ata.command & 0xfe) != 0x30)
        return;
    std::memcpy(&ata.data[ata.pos], &value, n);
    ata.pos += n;
    if (ata.pos == 512) {
        hard->write(ata.lba * 512, ata.data.data(), 512);
        ++ata.lba;
        ata.count = --ata.left;
        if (ata.left)
            ataNext();
        else
            ata.status = 0x50;
        ataInterrupt();
    }
}
} // namespace layer

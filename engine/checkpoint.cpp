#include "vm.h"
#include <type_traits>

namespace layer {
namespace {
// CRC32C over the complete payload, including the memory page bitmaps.
constexpr auto tables() {
    std::array<std::array<u32, 256>, 8> result{};
    for (u32 i = 0; i < 256; ++i) {
        u32 r = i;
        for (auto& column : result) {
            for (int j = 0; j < 8; ++j)
                r = (r >> 1) ^ ((r & 1) ? 0x82f63b78u : 0);
            column[i] = r;
        }
    }
    return result;
}

u32 update(u32 crc, const u8* p, size_t n) {
    static constexpr auto t = tables();
    while (n >= 8) {
        const u32 a = crc ^ le32(p), b = le32(p + 4);
        crc = t[7][u8(a)] ^ t[6][u8(a >> 8)] ^ t[5][u8(a >> 16)] ^ t[4][a >> 24] ^ t[3][u8(b)] ^
              t[2][u8(b >> 8)] ^ t[1][u8(b >> 16)] ^ t[0][b >> 24];
        n -= 8;
        p += 8;
    }
    while (n--)
        crc = t[0][u8(crc ^ *p++)] ^ (crc >> 8);
    return crc;
}

void requireState(bool ok) {
    if (!ok)
        throw Error("休眠记录不完整或已损坏");
}
} // namespace

// This format is private to a machine. A single field list is used for both
// directions. Never serialize a host pointer, object layout, file name, TLB or
// instruction cache. Disk objects are reopened by the caller before restoring.
class Checkpoint {
    File file;
    bool reading;
    u64 remaining;
    u32 crc = ~0u;

    void raw(void* p, size_t n) {
        if (!n)
            return;
        if (reading)
            requireState(std::fread(p, 1, n, file.f.get()) == n);
        else {
            if (n > remaining || std::fwrite(p, 1, n, file.f.get()) != n)
                throw Error("休眠保存失败，请检查存储空间");
            remaining -= n;
        }
    }

    void bytes(void* p, size_t n) {
        raw(p, n);
        crc = update(crc, static_cast<const u8*>(p), n);
    }

    template <class T> void field(T& x) {
        static_assert(std::endian::native == std::endian::little && sizeof(int) == 4 &&
                      sizeof(double) == 8);
        if constexpr (std::is_same_v<T, bool>) {
            u8 b = x;
            bytes(&b, 1);
            requireState(b <= 1);
            x = b;
        } else if constexpr (std::is_arithmetic_v<T>) {
            bytes(&x, sizeof x);
        } else if constexpr (std::is_same_v<T, Xmm>) {
            field(x.b);
        } else {
            for (auto& value : x)
                field(value);
        }
    }

    template <class... T> void fields(T&... x) { (field(x), ...); }

    template <class T> void expect(T value) {
        T other = value;
        field(other);
        if (value != other)
            throw Error("休眠版本、配置或磁盘不匹配");
    }

    template <class Q> void buffer(Q& q, u32 limit) {
        u32 n = u32(q.size());
        field(n);
        requireState(n <= limit);
        if (reading)
            q.resize(n);
        if constexpr (requires { q.data(); }) {
            static_assert(sizeof(typename Q::value_type) == 1);
            bytes(q.data(), n);
        } else {
            for (auto& v : q)
                field(v);
        }
    }

    // A bit per 4 KiB page. Untouched RAM stays anonymous and zero-filled
    // on restore. Also clear any preloaded kernel pages absent from the file.
    void memory(std::span<u8> ram) {
        static constexpr unsigned page = 4096;
        static constexpr u8 zero[page]{};
        const unsigned pages = unsigned(ram.size() / page);
        for (unsigned from = 0; from < pages; from += 64) {
            u8* base = ram.data() + size_t(from) * page;
            const unsigned count = std::min(64u, pages - from);
            u64 present = 0;
            if (!reading) {
                for (unsigned i = 0; i < count; ++i)
                    if (std::memcmp(base + i * page, zero, page))
                        present |= 1ULL << i;
            }
            field(present);
            if (count < 64)
                requireState(!(present >> count));
            for (unsigned i = 0; i < count;) {
                if (!(present & (1ULL << i))) {
                    if (reading && std::memcmp(base + i * page, zero, page))
                        std::memset(base + i * page, 0, page);
                    ++i;
                    continue;
                }
                unsigned begin = i;
                do {
                    ++i;
                } while (i < count && (present & (1ULL << i)));
                bytes(base + begin * page, (i - begin) * page);
            }
        }
    }

    void longMode(LongCpu& c) {
        expect(c.userTickMask == 63); // v1/v2 stored a boolean for Android timing
        fields(c.tickMask, c.q, c.ip, c.flags, c.start, c.fs, c.gs, c.kgs, c.gdtr, c.idtr, c.tss, c.ldt);
        fields(c.cs, c.ss, c.ds, c.es, c.fsSel, c.gsSel, c.tr, c.ldtr, c.gdtrLimit, c.idtrLimit);
        fields(c.cr0, c.cr2, c.cr3, c.cr4, c.dr, c.efer, c.star, c.lstar, c.cstar, c.sysmask, c.pat,
               c.tscBias);
        fields(c.sysCS, c.sysEip, c.sysEsp, c.tscAux, c.fcw, c.fsw, c.fp, c.tags, c.mxcsr, c.xmm, c.mm,
               c.mmActive);
        fields(c.inhibit, c.previousFault, c.previousPage, c.previousRoot, c.previousVector, c.repeats,
               c.compat32);
        if(c.wideVectors()){
            fields(c.xcr0,c.ymmHigh);
            requireState(c.xcr0==1 || c.xcr0==3 || c.xcr0==7);
        }
        requireState((c.tickMask == 0 || c.tickMask == c.userTickMask) && c.inhibit >= 0 &&
                     c.inhibit <= 2);
        if (reading)
            c.reset();
    }

    void clusterState(CpuCluster& g) {
        // Guests are stopped at a dispatch boundary. Host thread state and
        // cached translations are never serialised.
        expect(g.count);
        requireState(!g.gate.load());
        // Small clusters retain the original v5 layout, including unused
        // padding for four APICs. g.count is configuration-checked above.
        const unsigned slots=g.count<=4 ? 4 : maxCores;
        bytes(g.state.data(),slots);
        bytes(g.vector.data(),slots);
        fields(g.accounted,g.parallelSteps,g.selected);
        requireState(g.state[0]==2 && g.selected<g.count && g.parallelSteps<=g.accounted);
        for(unsigned i=0;i<g.count;++i) {
            auto& c=*g.cores[i];
            auto& a=g.local[i];
            requireState(g.state[i]<=3 && !c.gate && !c.reserved);
            if(i)longMode(c);
            fields(c.asleep,c.retired);
            fields(a.pending,a.service,a.priority,a.logical,a.format,a.spurious,
                   a.command,a.target,a.lvt,a.initial,a.divide,a.deadline,a.enabled);
            requireState(a.priority<=255 && !(a.divide&~11u) &&
                         (!(a.pending[0]&65535)) && !(a.service[0]&65535));
            if(reading){
                c.currentTick=g.vm.ticks;
                c.completed=0;
                c.delivery=-1;
            }
        }
    }

    void graphics(VirtGpu& g, u64 mem){
        if(g.renderer())throw Error("实验性 3D 暂不支持休眠");
        fields(g.bar,g.command,g.line,g.isr,g.status,g.deviceBank,g.driverBank,g.accepted,g.select);
        requireState(!(g.bar&4095) && g.line<16);
        for(auto& q:g.rings){
            fields(q.desc,q.available,q.used,q.size,q.read,q.written,q.enabled);
            requireState(q.size && q.size<=g.slots && !(q.size&(q.size-1)));
        }
        fields(g.selected,g.cursor,g.cursorX,g.cursorY,g.hotX,g.hotY,g.region.x,g.region.y,
                g.region.w,g.region.h,g.submitted,g.frames,g.rejected);
        u32 count=u32(g.objects.size());
        field(count);
        requireState(count<=g.resourceLimit);
        if(reading)g.objects.clear();
        auto item=g.objects.begin();
        unsigned allocated=0;
        for(u32 i=0;i<count;++i){
            u32 id=reading?0:item->first;
            field(id);
            requireState(id && (!reading || !g.objects.contains(id)));
            auto& obj=reading?g.objects[id]:(item++)->second;
            fields(obj.format,obj.w,obj.h);
            requireState(obj.w && obj.h && obj.w<=4096 && obj.h<=4096 && g.validFormat(obj.format));
            unsigned size=obj.w*obj.h*4;
            requireState(size<=g.byteLimit-allocated);
            allocated+=size;
            if(reading)obj.pixels.resize(size);
            requireState(obj.pixels.size()==size);
            bytes(obj.pixels.data(),size);
            u32 pieces=u32(obj.pages.size());
            field(pieces);
            requireState(pieces<=g.scatterLimit);
            if(reading)obj.pages.resize(pieces);
            u64 total=0;
            for(auto& page:obj.pages){
                fields(page.address,page.length);
                total+=page.length;
                requireState(page.length && page.address<=mem && page.length<=mem-page.address && total<=g.byteLimit);
            }
        }
        g.allocated=allocated;
        requireState(!g.selected || (g.objects.contains(g.selected) && g.objects.at(g.selected).fits(g.region)));
        requireState(!g.cursor || (g.objects.contains(g.cursor) && g.objects.at(g.cursor).w==64 &&
                                   g.objects.at(g.cursor).h==64 && g.hotX<64 && g.hotY<64));
    }

    void armState(Arm64& c, u32 version) {
        fields(c.x, c.sp, c.pc, c.here, c.ps, c.fpcr, c.fpsr, c.last);
        for (auto& v : c.vec)
            fields(v.lo, v.hi);
        fields(c.vbar, c.elr, c.spsr, c.far, c.esr, c.par, c.context, c.tpidr, c.cpacr, c.mair, c.sctlr,
               c.tcr, c.ttbr);
        fields(c.exclusive, c.exclusiveSize, c.cntkctl);
        for (auto& t : c.timers)
            fields(t.ctl, t.compare);
        for (unsigned i=0; i<(version>=5 ? 6u : 2u); ++i) {
            auto& d = c.disks[i];
            fields(d.desc, d.driver, d.device, d.bank, d.driverBank, d.high, d.selector, d.count,
                   d.ready);
        }
        buffer(c.input, 4096);
        fields(c.uart, c.dist, c.ctl, c.pmr, c.gicCfg, c.enable, c.pending, c.active, c.group,
               c.priority);
        if (c.ps & Arm64::A32) {
            requireState(c.lead().compat32 && (c.ps & 0x21f) == Arm64::A32 &&
                         c.pc <= UINT32_MAX && !(c.pc & (c.ps & Arm64::Thumb ? 1 : 3)));
        } else {
            requireState((c.ps & 15) == 0 || (c.ps & 15) == 4 || (c.ps & 15) == 5);
        }
        if (version >= 6) {
            bool online = c.isOnline.load(), waiting = c.wfi.load();
            u32 sgi = c.sgiPending.load();
            fields(online, waiting, sgi);
            requireState(sgi <= 0xffff && (!waiting || online));
            if (c.exclusive != ~0ULL) {
                unsigned n = c.exclusiveSize;
                requireState(online && n && n <= 16 && !(n & (n-1)) && !(c.exclusive & (n-1)) &&
                             c.exclusive - Arm64::base <= c.m.ram.size() - n);
                if (reading)
                    c.lead().watched[(c.exclusive-Arm64::base)>>12] += Arm64::reservationWatch;
            }
            if (reading) {
                c.isOnline.store(online);
                c.wfi.store(waiting);
                c.sgiPending.store(sgi);
                c.nextIrq = 0;
            }
        } else if (reading) {
            // Old records contained a virtual address, not a physical
            // reservation. A failed STXR is safe on a context switch.
            c.exclusive = ~0ULL;
            c.exclusiveSize = 0;
        }
        if (reading)
            c.invalidate();
    }

    void inputState(VirtInput& t) {
        bool attached = t.present;
        fields(t.present, t.bar, t.command, t.line, t.isr, t.status, t.select, t.subselect, t.deviceBank,
               t.driverBank, t.accepted, t.current, t.pressed);
        requireState((!t.present || attached) && !(t.bar & 0xfff) && t.line >= 9 && t.line <= 11);
        for (auto& q : t.queues) {
            fields(q.desc, q.avail, q.used, q.size, q.last, q.end, q.enabled);
            requireState(q.size && q.size <= VirtInput::capacity && !(q.size & (q.size - 1)));
        }
        requireState(!t.queues[0].enabled || t.queues[0].size >= (t.keys ? 2 : 4));
        u16 count = u16(t.pending.size());
        field(count);
        requireState(count <= (t.keys ? VirtInput::keyBacklog : VirtInput::backlog));
        if (reading)
            t.pending.resize(count);
        for (auto& p : t.pending) {
            fields(p.x, p.y, p.down);
            requireState(t.keys ? (p.x > 0 && p.x <= 111 && !p.y) : (p.x <= 2047 && p.y <= 2047));
        }
    }

    void devices(Machine& v, u32 version) {
        for (Pic* p : {&v.master, &v.slave}) {
            fields(p->base, p->mask, p->pending, p->service, p->stage, p->icw4, p->single, p->readISR,
                   p->automatic);
            requireState(p->stage <= 3 && p->base <= 248);
        }
        auto& ata = v.ata;
        fields(ata.feature, ata.error, ata.count, ata.sector, ata.cylLow, ata.cylHigh, ata.head,
               ata.status, ata.command, ata.control, ata.data, ata.pos, ata.left, ata.lba);
        requireState(ata.pos <= 512 && ata.left <= 256);
        field(v.blocks.address);
        for (unsigned i=0; i<(version==6 || v.bundled[0]?6u:2u); ++i) {
            auto& drive=v.blocks.devices[i];
            if (version == 6) expect(drive.disk ? drive.disk->size() : 0ULL);
            expect(bool(drive.disk));
            expect(drive.ro);
            fields(drive.command, drive.bar, drive.features, drive.pfn, drive.queue, drive.last,
                   drive.used, drive.status, drive.isr, drive.irq);
            requireState(drive.irq < 16);
        }
        auto& mouse = v.pointer;
        fields(mouse.enabled, mouse.tablet, mouse.remote, mouse.pressed, mouse.argument, mouse.resolution,
               mouse.rate);
        buffer(mouse.bytes, Pointer::limit);
        fields(v.videoMode, v.cursor, v.cursorShown, v.palette, v.crtcIndex, v.dacIndex, v.dacChannel,
               v.port61, v.cmosIndex, v.crtc, v.cmos, v.keyboardCommand, v.kbdControl);
        requireState(v.dacChannel < 3 && v.cmosIndex < 128 && v.cursor >= 0 && v.cursor < 2000);
        buffer(v.rawKeys, 4096);
        buffer(v.comIn, 4096);
        buffer(v.biosKeys, 128);
        fields(v.serialRegs, v.divisor, v.txInterrupt, v.pitReload, v.pitLatch, v.pitTemp, v.pitStart,
               v.nextTick, v.pitAccess, v.pitMode, v.pitHigh, v.pitReadHigh, v.pitLatched, v.biosTicks,
               v.bootTime, v.lastRtc, v.calendar);
        requireState(v.pitReload > 0 && v.pitReload <= 65536 && v.pitAccess <= 3 && v.pitMode <= 5 &&
                     v.bootTime >= 0 && v.bootTime < (1LL << 48));
    }

  public:
    Checkpoint(const std::string& name, bool load, u64 limit = UINT64_MAX)
        : file(name, load ? "rb" : "wb"), reading(load), remaining(limit) {
        if (load && std::fseek(file.f.get(), 0, SEEK_SET))
            throw Error("无法读取休眠记录");
    }

    void transfer(Machine& v, const Bytes& identity, Bytes& console) {
        // File starts with "LYRS", followed by a little-endian version.
        expect(u32(0x5352594c));
        // ARM v3 stores the CPU and keyboard. v4 adds the real-time clock.
        // Keep the old single-core x86 layout. v5 adds a topology record.
        bool extended=v.cluster || v.bundled[0] || v.blocks.gpu.present();
        // ARM v6 records the whole topology while all workers are parked.
        // A single-core file must never revive an incomplete SMP machine.
        u32 version = v.arm ? 6 : extended ? 5 : 2;
        field(version);
        if (version == 6 && v.arm) {
            expect(v.arm->coreCount());
            expect(v.blocks.gpu.present());
        } else if ((v.arm && v.arm->coreCount() != 1) ||
                   (extended ? version!=5 : v.arm ? (version!=3 && version!=4) : (version!=1 && version!=2)))
            throw Error("休眠版本不兼容");
        if (version == 5) {
            expect(bool(v.cluster));
            expect(bool(v.bundled[0]));
            expect(v.blocks.gpu.present());
            for(const auto& disk:v.bundled)
                expect(disk ? disk->size() : 0ULL);
        }
        requireState(identity.size() == 32);
        for (u8 b : identity)
            expect(b);
        expect(u64(v.ram.size()));
        expect(v.display.w);
        expect(v.display.h);
        expect(v.screenFirst);
        expect(v.linuxBoot);
        expect(bool(v.longCpu));
        expect(v.bootDrive);
        expect(v.emuStart);
        u64 maxEmulated = v.emuCount;
        field(v.emuCount);
        requireState(v.emuCount == 0 || v.emuCount == maxEmulated);
        for (Disk* disk : {v.floppy, v.hard, v.optical}) {
            expect(disk ? disk->size() : 0ULL);
            expect(disk && disk->writable());
        }
        fields(v.r, v.ip, v.flags, v.cr0, v.cr2, v.cr3, v.cr4);
        for (auto& s : v.seg)
            fields(s.selector, s.base, s.limit, s.access);
        fields(v.gdtr.address, v.gdtr.limit, v.idtr.address, v.idtr.limit, v.steps, v.ticks, v.halted,
               v.waiting);
        fields(v.startIp, v.inhibit, v.irqFaults, v.tscBase, v.msrSysCS, v.msrSysIP, v.msrSysSP, v.efer,
               v.pat, v.debugRegs);
        fields(v.fpuControl, v.fpuStatus, v.st, v.fpTag, v.mxcsr, v.xmm, v.mm, v.mmActive);
        requireState(v.inhibit >= 0 && v.inhibit <= 2);
        if (v.longCpu)
            longMode(*v.longCpu);
        if (v.cluster)
            clusterState(*v.cluster);
        if (v.blocks.gpu.present())
            graphics(v.blocks.gpu,v.ram.size());
        devices(v, version);
        if (version >= 2)
            inputState(v.blocks.tablet);
        else
            v.blocks.tablet.attach(false);
        if (v.arm) {
            for (unsigned i=0; i<v.arm->coreCount(); ++i)
                armState(v.arm->cpuAt(i), version);
            inputState(v.arm->keyboard);
            Arm64& a = *v.arm;
            if (version >= 4) {
                fields(a.rtcLoad, a.rtcMatch, a.rtcStart, a.rtcDeadline, a.rtcEnabled);
                requireState(a.rtcStart <= v.ticks);
            } else {
                a.rtcLoad = u32(v.bootTime);
                a.scheduleAlarm(false);
            }
        }
        buffer(v.serial, 131072);
        buffer(console, 65536);
        field(v.display.written);
        bytes(v.display.data.data(), v.display.data.size());
        memory(v.ram);
        u32 trailer = ~crc;
        raw(&trailer, sizeof trailer);
        if (reading) {
            requireState(trailer == ~crc && std::fgetc(file.f.get()) == EOF &&
                         !std::ferror(file.f.get()));
            v.resetTranslations();
            v.idleTicks = 0;
            if (v.display.active() && v.display.written) {
                v.display.damage(0,0,v.display.w,v.display.h);
            }
        } else {
            file.sync();
        }
    }
};

void Machine::saveState(const std::string& path, const Bytes& identity, Bytes console, u64 allowance) {
    if (stopped || reboot || !error.empty())
        throw Error("当前虚拟机已停止");
    Checkpoint(path, false, allowance).transfer(*this, identity, console);
}

Bytes Machine::loadState(const std::string& path, const Bytes& identity) {
    if (stopped || steps || reboot || !error.empty())
        throw Error("只能在启动前恢复休眠");
    Bytes console;
    try {
        Checkpoint(path, true).transfer(*this, identity, console);
    } catch (...) {
        // No code may execute from a partly read or corrupt record.
        stopped = true;
        throw;
    }
    return console;
}
} // namespace layer

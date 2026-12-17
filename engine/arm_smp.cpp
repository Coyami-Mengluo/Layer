#include "arm64.h"
#include "vm.h"
#include <algorithm>
#include <bit>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace layer {

class Arm64Smp {
    Arm64& primary;
    unsigned total;
    std::vector<std::unique_ptr<Arm64>> secondaries;

    // Persistent worker pool for secondary cores (1 .. total-1)
    std::vector<std::thread> workers;
    std::mutex workMu;
    std::condition_variable workCv, doneCv;
    u64 round = 0;
    unsigned remainingWorkers = 0;
    unsigned currentSlice = 0;
    bool shutdown = false;

    std::vector<u64> workerSteps;
    std::string workerError;

    void workerLoop(unsigned idx) {
        Arm64& cpu = *secondaries[idx];
        u64 seen = 0;
        for (;;) {
            unsigned slice = 0;
            {
                std::unique_lock<std::mutex> lk(workMu);
                workCv.wait(lk, [&] { return shutdown || round != seen; });
                if (shutdown) return;
                seen = round;
                slice = currentSlice;
            }
            u64 retired = 0;
            std::string err;
            if (cpu.isOnline.load(std::memory_order_acquire)) {
                try {
                    retired = cpu.runCore(slice);
                } catch (const Error& e) {
                    err = e.what();
                } catch (const std::exception& e) {
                    err = e.what();
                }
            }
            {
                std::lock_guard<std::mutex> lk(workMu);
                workerSteps[idx] = retired;
                if (!err.empty() && workerError.empty()) workerError = std::move(err);
                if (--remainingWorkers == 0) doneCv.notify_one();
            }
        }
    }

  public:
    std::atomic<u32> tlbGen{1};

    Arm64Smp(Arm64& p, unsigned count) : primary(p), total(count), workerSteps(count > 1 ? count - 1 : 0, 0) {
        secondaries.reserve(count > 1 ? count - 1 : 0);
        for (unsigned i = 1; i < count; ++i) {
            auto sec = std::make_unique<Arm64>(p.m, i, &p);
            secondaries.push_back(std::move(sec));
        }
        for (unsigned i = 0; i < secondaries.size(); ++i)
            workers.emplace_back(&Arm64Smp::workerLoop, this, i);
    }

    ~Arm64Smp() {
        {
            std::lock_guard<std::mutex> lk(workMu);
            shutdown = true;
        }
        workCv.notify_all();
        for (auto& t : workers)
            if (t.joinable()) t.join();
    }

    unsigned coreCount() const { return total; }

    unsigned onlineCount() const {
        unsigned n = primary.isOnline.load(std::memory_order_acquire) ? 1 : 0;
        for (const auto& s : secondaries)
            if (s->isOnline.load(std::memory_order_acquire)) ++n;
        return n;
    }

    Arm64* core(unsigned id) {
        if (id == 0) return &primary;
        if (id < total) return secondaries[id - 1].get();
        return nullptr;
    }

    u64 cpuOn(u64 targetMpidr, u64 entryAddr, u64 contextId) {
        // CPU 0 can be off while a secondary is the sole running CPU.
        Arm64* target = core(unsigned(targetMpidr & 0xff));
        if (!target) return u64(-2); // PSCI_INVALID_PARAMETERS
        if (target->isOnline.load(std::memory_order_acquire))
            return u64(-4); // PSCI_ALREADY_ON
        target->resetForCpuOn(entryAddr, contextId);
        target->isOnline.store(true, std::memory_order_release);
        return 0; // PSCI_SUCCESS
    }

    u64 affinityInfo(u64 targetMpidr) const {
        u64 id = targetMpidr & 0xffULL;
        if (id >= total) return u64(-2);
        if (id == 0) return primary.isOnline.load(std::memory_order_acquire) ? 0 : 1;
        return secondaries[size_t(id - 1)]->isOnline.load(std::memory_order_acquire) ? 0 : 1;
    }

    void sendSgi(unsigned sender, unsigned filter, unsigned targetMask, unsigned sgiId) {
        u32 bit = 1u << (sgiId & 15);
        for (unsigned c = 0; c < total; ++c) {
            bool hit = (filter == 0 && (targetMask & (1u << c))) ||
                       (filter == 1 && c != sender) ||
                       (filter == 2 && c == sender);
            if (!hit) continue;
            if (auto* target = core(c)) {
                target->sgiPending.fetch_or(bit, std::memory_order_release);
                target->wfi.store(false, std::memory_order_release);
            }
        }
    }

    void broadcastTlbInvalidate() {
        tlbGen.fetch_add(1, std::memory_order_release);
    }

    void idle() {
        auto& vm = primary.m;
        u64 until = vm.ticks + Arm64::hz / 100;
        if (primary.rtcEnabled && primary.rtcDeadline > vm.ticks)
            until = std::min(until, primary.rtcDeadline);
        for (unsigned i = 0; i < total; ++i) {
            auto& c = *core(i);
            if (!c.isOnline.load()) continue;
            for (auto& t : c.timers)
                if ((t.ctl & 3) == 1 && t.compare > vm.ticks)
                    until = std::min(until, t.compare);
        }
        if (vm.cooperative) {
            vm.idleTicks += (until - vm.ticks) * Machine::normalIdle / (Arm64::hz / 100);
            if (vm.idleTicks >= vm.idleQuantum) vm.halted = true;
        }
        vm.ticks = until;
        for (unsigned i = 0; i < total; ++i) {
            auto& c = *core(i);
            if (c.isOnline.load() && c.irq() != 1023) c.wfi.store(false);
        }
    }

    void runParallel(unsigned budget) {
        primary.m.idleTicks = 0;
        primary.m.halted = false;
        while (budget && !primary.m.stopped && !primary.m.halted) {
            unsigned nOnline = onlineCount();
            if (!nOnline) {
                primary.m.halted = true;
                break;
            }
            unsigned runnableMask = 0;
            unsigned nRunnable = 0;
            for (unsigned i = 0; i < total; ++i) {
                auto& c = *core(i);
                if (!c.isOnline.load(std::memory_order_acquire)) continue;
                if (c.wfi.load(std::memory_order_acquire)) {
                    if (c.irq() == 1023) continue;
                    c.wfi.store(false, std::memory_order_release);
                }
                runnableMask |= (1u << i);
                ++nRunnable;
            }
            if (nRunnable == 0) {
                idle();
                budget = budget > 4096u ? budget - 4096u : 0;
                continue;
            }
            if (nRunnable == 1 || budget < nRunnable) {
                unsigned idx = unsigned(std::countr_zero(runnableMask));
                unsigned maxSlice = primary.m.translateBlocks ? 524288u : 65536u;
                unsigned slice = std::min(budget, maxSlice);
                u64 done = 0;
                try {
                    done = core(idx)->runCore(slice);
                } catch (const std::exception& e) {
                    primary.m.error = e.what();
                    primary.m.stopped = true;
                }
                if (done) {
                    primary.m.steps += done;
                    primary.m.ticks += done;
                    budget = done >= budget ? 0 : budget - unsigned(done);
                } else if (!primary.m.stopped) {
                    idle();
                    budget = budget > 4096u ? budget - 4096u : 0;
                }
                continue;
            }
            unsigned maxSlice = primary.m.translateBlocks ? 524288u : 65536u;
            unsigned slice = std::max(1u, std::min(budget / nRunnable, maxSlice));
            {
                std::lock_guard<std::mutex> lk(workMu);
                currentSlice = slice;
                remainingWorkers = unsigned(secondaries.size());
                workerError.clear();
                ++round;
            }
            workCv.notify_all();

            u64 primaryDone = 0;
            try {
                if (primary.isOnline.load(std::memory_order_acquire))
                    primaryDone = primary.runCore(slice);
            } catch (const std::exception& e) {
                primary.m.error = e.what();
            }

            {
                std::unique_lock<std::mutex> lk(workMu);
                doneCv.wait(lk, [&] { return remainingWorkers == 0; });
                if (primary.m.error.empty()) primary.m.error = workerError;
                if (!primary.m.error.empty()) primary.m.stopped = true;
            }

            u64 totalDone = primaryDone;
            u64 maxCoreDone = primaryDone;
            for (u64 ws : workerSteps) {
                totalDone += ws;
                if (ws > maxCoreDone) maxCoreDone = ws;
            }
            primary.m.steps += totalDone;
            if (totalDone == 0) {
                idle();
                budget = budget > 4096u ? budget - 4096u : 0;
            } else {
                primary.m.ticks += maxCoreDone;
                budget = totalDone >= budget ? 0 : budget - unsigned(totalDone);
            }
        }
    }
};

void Arm64::SmpDeleter::operator()(Arm64Smp* p) const { delete p; }

void Arm64::initSmp(unsigned cores) {
    if (cores > 1 && !smp)
        smp.reset(new Arm64Smp(*this, cores));
}

unsigned Arm64::onlineCount() const {
    return smp ? smp->onlineCount() : 1;
}

unsigned Arm64::coreCount() const {
    return smp ? smp->coreCount() : 1;
}

u64 Arm64::psciCpuOn(u64 target, u64 entry, u64 ctx) {
    auto guard = lockDevice();
    Arm64* p = primary ? primary : this;
    return p->smp ? p->smp->cpuOn(target, entry, ctx) : u64(-2);
}

u64 Arm64::psciAffinityInfo(u64 target) const {
    const Arm64* p = primary ? primary : this;
    if (p->smp) return p->smp->affinityInfo(target);
    return (target & 0xff) == 0 ? 0 : u64(-2);
}

void Arm64::sendSgi(unsigned filter, unsigned targetMask, unsigned sgiId) {
    Arm64* p = primary ? primary : this;
    if (p->smp) {
        p->smp->sendSgi(coreId, filter, targetMask, sgiId);
    } else if (filter == 2 || (targetMask & 1)) {
        sgiPending.fetch_or(1u << (sgiId & 15), std::memory_order_release);
    }
}

void Arm64::broadcastTlbInvalidate() {
    invalidate();
    Arm64* p = primary ? primary : this;
    if (p->smp) p->smp->broadcastTlbInvalidate();
}

void Arm64::syncTlbShootdown() {
    Arm64* p = primary ? primary : this;
    if (!p->smp) return;
    u32 g = p->smp->tlbGen.load(std::memory_order_acquire);
    if (seenTlbGen != g) {
        seenTlbGen = g;
        invalidate();
    }
}

Arm64& Arm64::cpuAt(unsigned index) {
    return index ? *lead().smp->core(index) : lead();
}

// Upgrades always release the read lease first. Nested accesses (e.g. a
// monitored store or a fault during an exclusive operation) reuse ownership.
Arm64::BusLock::BusLock(Arm64& c) : cpu(c), outer(!c.editing && (c.primary || c.smp)) {
    if (!outer) return;
    if (cpu.execution) cpu.execution->unlock();
    cpu.lead().bus.lock();
    cpu.editing = true;
}

Arm64::BusLock::~BusLock() {
    if (!outer) return;
    cpu.editing = false;
    cpu.lead().bus.unlock();
    if (cpu.execution) cpu.execution->lock();
}

void Arm64::resetForCpuOn(u64 entry, u64 ctx) {
    std::memset(x, 0, sizeof(x));
    sp[0] = sp[1] = 0;
    std::memset(vec, 0, sizeof(vec));
    x[0] = ctx;
    pc = entry;
    here = entry;
    ps = 0x3c5;
    fpcr = fpsr = last = 0;
    vbar = elr = spsr = far = esr = par = context = 0;
    tpidr[0] = tpidr[1] = tpidr[2] = 0;
    cpacr = mair = tcr = ttbr[0] = ttbr[1] = 0;
    sctlr = 0x30d00800;
    exclusive = ~0ULL;
    exclusiveSize = 0;
    cntkctl = 0;
    timers[0] = timers[1] = Timer{};
    sgiPending.store(0, std::memory_order_relaxed);
    wfi.store(false, std::memory_order_relaxed);
    invalidate();
}

void Arm64::run(unsigned budget) {
    m.idleTicks = 0;
    m.halted = false;
    try {
        if (smp) smp->runParallel(budget);
        else runCore(budget); // single-core timing is accounted per instruction
    } catch (const std::exception& e) {
        m.error = e.what();
        m.stopped = true;
    }
}

} // namespace layer

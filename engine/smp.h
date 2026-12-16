#pragma once
#include "media.h"
#include <array>
#include <memory>
#include <atomic>
#include <exception>
#include <thread>
#include <vector>

namespace layer {
class Machine;
class LongCpu;

// The legacy xAPIC flat logical destination mask has one bit per vCPU.
inline constexpr unsigned maxCores = 8;
inline constexpr u32 busOwner = 1u << maxCores;
inline constexpr u32 busRequest = 2*busOwner;

// xAPIC with a virtual-wire PIC on the bootstrap processor. The interrupt
// controller owns the in-service and pending vectors independently per CPU.
struct LocalApic {
    static constexpr u32 base = 0xfee00000;
    std::array<u32, 8> pending{}, service{};
    u32 priority = 0, logical = 0, format = ~0u, spurious = 0xff, command = 0, target = 0;
    std::array<u32, 6> lvt{65536, 65536, 65536, 65536, 65536, 65536};
    u32 initial = 0, divide = 0;
    u64 deadline = UINT64_MAX;
    bool enabled = true;
    u32 read(unsigned id, unsigned offset, u64 now) const;
    void write(unsigned offset, u32 value, u64 now);
    void poll(u64 now);
    void post(unsigned vector);
    int take(bool commit);
    u64 duration(u32 count) const;
};

class CpuCluster {
    friend class Checkpoint;
    friend class LongCpu;
    friend class Machine;
    friend struct ClusterTest;
    friend struct TranslationTest;
    Machine& vm;
    unsigned count;
    // Odd generations have no writable fast mapping on ANY core. Only
    // publish protection between dispatches. Writers drop it with the bus
    // reserved, after the last possible native edge has gone out of scope.
    std::vector<u32> codePages;
    void publishCodePages();
    std::array<std::unique_ptr<LongCpu>, maxCores-1> secondary;
    std::array<LongCpu*, maxCores> cores{};
    std::array<LocalApic, maxCores> local{};
    // 0 waits for INIT, 1 waits for SIPI, 2 runs, 3 queues a real-mode start.
    std::array<u8, maxCores> state{2}, vector{};
    unsigned selected = 0;
    unsigned nextSmallSlice = 0; // fairness hint, not architectural state
    // Written only while the bus is reserved or all lanes are parked.
    bool extended=false,interrupted=false;
    void reschedule(){if(extended)interrupted=true;}
    u64 accounted = 0;
    u64 parallelSteps = 0;
    struct alignas(64) Lane {
        std::thread thread;
        std::exception_ptr error;
        std::atomic<unsigned> order{0};
    };
    std::array<Lane,maxCores> lanes;
    alignas(64) std::atomic<u32> gate{0};
    void work(unsigned index, unsigned instructions) noexcept;
    void worker(unsigned index);
    void dispatch(const std::array<unsigned,maxCores>& active,unsigned n,unsigned instructions);
    void describe();
    void start(unsigned index);
    void send(unsigned from, u32 command);
    void prepare(unsigned index);
    static u64 interactiveAdvance(u64 elapsed,u64 ns,u64 remaining,unsigned boost);
    bool idle();

  public:
    CpuCluster(Machine&, unsigned n);
    ~CpuCluster();
    void run(unsigned budget);
    std::string status() const;
    unsigned online() const;
};
} // namespace layer

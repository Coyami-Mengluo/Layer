#pragma once
#include "vm.h"
#include <chrono>

namespace layer {
// Optional Windows x64 test accelerator. It shares the portable machine's
// memory and devices. A run is bounded by real time, never by a made-up
// guest instruction count, and must not be mixed with Machine::run.
class WinCpu {
    struct State;
    std::unique_ptr<State> state;
  public:
    explicit WinCpu(Machine& vm);
    ~WinCpu();
    static std::string timerArgument();
    void run(std::chrono::milliseconds duration);
    u64 exits()const;
    u64 interrupts()const;
    u64 position()const;
};
} // namespace layer

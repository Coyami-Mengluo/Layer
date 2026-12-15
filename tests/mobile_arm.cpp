// Standalone ARM guest check. Compile this file instead of engine.cpp for
// both revisions. No image is required, and no host signal handler is used.
#include "vm.h"
#include <chrono>
#include <iostream>

namespace layer {
struct TranslationTest {
    static void run() {
        auto vm = std::make_unique<Machine>(4);
        auto cpu = std::make_unique<Arm64>(*vm);
        auto* ram = vm->ram.data();
        cpu->sctlr |= 1;
        cpu->tcr = 39;
        cpu->ttbr[0] = Arm64::base + 0x1000;
        cpu->vbar = 0x40000;
        put64(ram + 0x1000, Arm64::base | 0x401); // 2 MiB mapped, next block missing
        constexpr u64 pc = 0x8000;
        put32(ram + pc, 0xf9400020); // LDR X0,[X1]
        put32(ram + pc + 4, 0x17ffffff); // B back
        put64(ram + 0x10000, 42);
        for (bool fault : {false, true}) {
            cpu->x[1] = fault ? 0x200000 : 0x10000;
            cpu->x[0] = 0;
            auto begin = std::chrono::steady_clock::now();
            unsigned n = fault ? 100000 : 12000000;
            if (fault) {
                // Time repeated delivery only. There is no guest fault handler
                // here: do not extrapolate this to an operating system boot.
                for (unsigned i = 0; i < n; ++i) {
                    cpu->pc = pc;
                    cpu->run(1);
                    if (cpu->pc != cpu->vbar + 0x200 || cpu->elr != pc || cpu->far != 0x200000 ||
                        cpu->esr != 0x96000006 || cpu->x[0] || vm->stopped)
                        throw Error("ARM data abort failed");
                }
            } else {
                cpu->pc = pc;
                cpu->run(2 * n);
                if (cpu->pc != pc || cpu->x[0] != 42 || vm->stopped)
                    throw Error("ARM load loop failed");
            }
            auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
            std::cout << (fault ? "ARM64-fault" : "ARM64-LDR-B") << " iterations=" << n
                      << " ns/iter=" << seconds * 1e9 / n << " checksum=OK\n";
        }
    }
};
} // namespace layer

int main() {
    try {
        layer::TranslationTest::run();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

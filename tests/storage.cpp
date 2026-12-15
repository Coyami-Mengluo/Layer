// Run via tests/storage.py. No guest image or external libraries required.
#include "media.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

using namespace layer;

namespace {
constexpr unsigned cluster = 65536, block = 4096;

void check(bool ok, const char* reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

template <class F>
void rejected(F test) {
    try {
        test();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error("expected a disk error");
}

void verify() {
    Bytes stored = {1, 3, 0, 0xfc, 0xff, 6, 7};
    rejected([&] { inflateCluster(stored, 3); }); // Truncated uncompressed block.
    stored.push_back(8);
    check(inflateCluster(stored, 3) == Bytes({6, 7, 8}), "stored block");
    const auto original = Image("base.raw").read(0, 80 * cluster);
    // Cross 64 KiB boundaries and evict compressed entries, then revisit.
    for (auto path : {"base.raw", "base.qcow2", "packed.qcow2"}) {
        Image image(path);
        Disk disk(image);
        check(image.read(0, original.size()) == original, "wrong image contents");
        Bytes buf(block + 7);
        for (unsigned i = 0; i < 2 * 79; ++i) {
            unsigned at = (1 + 17 * i % 79) * cluster - 7;
            disk.read(at, buf.data(), buf.size());
            check(std::equal(buf.begin(), buf.end(), original.begin() + at), "cross-cluster read");
        }
        rejected([&] { disk.read(UINT64_MAX, buf.data(), 1); });
        rejected([&] { disk.read(disk.size() - 1, buf.data(), 2); });
    }

    Image small("small.qcow2");
    for (unsigned i = 0; i < 519; ++i) {
        unsigned table = i * 257 % 519;
        auto bytes = small.read(table * 64 * 512, 3 * 512);
        check(le32(bytes.data()) == table + 1, "wrong L2 page");
        check(std::all_of(bytes.begin() + 512, bytes.end(), [](u8 b) { return !b; }),
              "zero flag and sparse cluster");
    }

    Image bad("broken.qcow2");
    for (unsigned i = 0; i < 65; ++i)
        bad.read(i * cluster, 1);
    for (unsigned i = 0; i < 2; ++i) {
        rejected([&] { bad.read(65 * cluster, 1); });
        rejected([&] { bad.read(66 * cluster, 1); });
        check(bad.read(67 * cluster, 1)[0] == 1 + (67 * 16) % 251, "failed refill poisoned cache");
    }

    Image base("packed.qcow2");
    Disk delta(base, "changes.delta");
    File file("target.raw", "r+b");
    Disk raw(Disk::PrivateBlank{file});
    const Bytes mark(512, 0x77);
    for (auto disk : {&raw, &delta}) {
        disk->write(cluster - 1, mark.data(), mark.size());
        rejected([&] { disk->write(disk->size() - 1, mark.data(), 2); });
    }
    // Independent handles must see both writes even before explicit FLUSH/close.
    Disk second(base, "changes.delta");
    Bytes readback(mark.size());
    second.read(cluster - 1, readback.data(), readback.size());
    check(readback == mark, "delta not visible");
    std::fill(readback.begin(), readback.end(), 0);
    File("target.raw").read(cluster - 1, readback.data(), readback.size());
    check(readback == mark, "raw write not visible");
    check(base.read(cluster - 1, 2) == Bytes({original[cluster - 1], original[cluster]}),
          "base not immutable");
    raw.flush();
    raw.sync();
    delta.sync();
}

void measure(const char* path, unsigned workingSet, unsigned operations, bool write = false) {
    // Fresh Image each pass: include cache fills, exclude open and final sync.
    using Clock = std::chrono::steady_clock;
    std::array<double, 5> samples;
    Bytes data(block, 0x77);
    for (auto& sample : samples) {
        Image image(path);
        Disk base(image);
        File file("target.raw", "r+b");
        Disk target(Disk::PrivateBlank{file});
        auto begin = Clock::now();
        for (unsigned i = 0; i < operations; ++i) {
            unsigned at = (17 * i % workingSet) * cluster + (i / workingSet % 16) * block;
            if (write)
                target.write(at, data.data(), block);
            else {
                base.read(at, data.data(), block);
                check(data.front() == 1 + (at / block) % 251, "benchmark mismatch");
            }
        }
        sample = std::chrono::duration<double, std::nano>(Clock::now() - begin).count() / operations;
        if (write)
            target.sync();
    }
    std::sort(samples.begin(), samples.end());
    std::printf("%-13s %5s %2u clusters %5u ops: %9.1f ns/op (median of 5)\n",
                write ? "target.raw" : path, write ? "write" : "read", workingSet, operations, samples[2]);
}
} // namespace

int main(int argc, char** argv) {
    verify();
    std::puts("Storage checks passed");
    if (argc == 2 && !std::strcmp(argv[1], "--benchmark")) {
        measure("base.raw", 80, 32768);
        measure("base.qcow2", 80, 32768);
        measure("packed.qcow2", 16, 512);
        measure("packed.qcow2", 80, 320);
        measure("base.raw", 80, 16384, true);
    }
}

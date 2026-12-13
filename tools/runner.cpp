#include "vm.h"
#include <chrono>
#include <iostream>
#include <sstream>
using namespace layer;

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            std::cerr << "layer-run IMAGE [--ram MiB] [--steps N] [--cmd TEXT] [--trace N] [--keys TEXT] "
                         "[--initrd FILE] [--delta FILE] [--blank FILE] [--disk] [--upon TEXT] [--expect "
                         "TEXT] [--display WIDTHxHEIGHT] [--bits 32|64] [--arch x86|x86_64|arm64] "
                         "[--sample INTERVAL]\n";
            return 2;
        }
        u64 limit = 50000000, trace = UINT64_MAX, sample = 0;
        unsigned mb = 128, width = 0, height = 0, arch = Boot::Auto;
        std::string cmd, changes, blank, initrd, expect, stream;
        std::vector<std::string> upon, keys;
        size_t sent = 0;
        bool fromHard = false, custom = false;
        for (int i = 2; i < argc; i++) {
            std::string opt = argv[i];
            if (opt == "--disk") {
                fromHard = true;
                continue;
            }
            if (++i >= argc)
                throw Error("missing value");
            if (opt == "--ram") {
                auto amount = std::stoull(argv[i]);
                if (amount > Memory::maxMiB)
                    throw Error("Invalid RAM size");
                mb = unsigned(amount);
            } else if (opt == "--bits") {
                std::string mode(argv[i]);
                if (mode != "32" && mode != "64")
                    throw Error("Expected --bits 32 or 64");
                if (arch)
                    throw Error("Choose one of --arch or --bits");
                arch = mode == "32" ? Boot::I386 : Boot::Any64;
            } else if (opt == "--arch") {
                if (arch)
                    throw Error("Choose one of --arch or --bits");
                std::string name(argv[i]);
                if (name == "x86" || name == "i386" || name == "i686")
                    arch = Boot::I386;
                else if (name == "amd64" || name == "x86_64" || name == "x86-64")
                    arch = Boot::Amd64;
                else if (name == "arm64" || name == "aarch64")
                    arch = Boot::Aarch64;
                else
                    throw Error("Expected --arch x86, x86_64 or arm64");
            } else if (opt == "--display") {
                std::string dim(argv[i]);
                auto sep = dim.find('x');
                if (sep == std::string::npos || sep == 0 || sep > 4 || sep + 1 >= dim.size() ||
                    dim.size() > sep + 5 || dim.find_last_of('x') != sep ||
                    dim.find_first_not_of("0123456789x") != std::string::npos)
                    throw Error("Expected WIDTHxHEIGHT");
                width = unsigned(std::stoul(dim.substr(0, sep)));
                height = unsigned(std::stoul(dim.substr(sep + 1)));
                if (!width || !height)
                    throw Error("Invalid screen size");
            } else if (opt == "--steps")
                limit = std::stoull(argv[i]);
            else if (opt == "--trace")
                trace = std::stoull(argv[i]);
            else if (opt == "--sample")
                sample = std::stoull(argv[i]);
            else if (opt == "--keys")
                keys.emplace_back(argv[i]);
            else if (opt == "--upon")
                upon.emplace_back(argv[i]);
            else if (opt == "--expect")
                expect = argv[i];
            else if (opt == "--cmd") {
                custom = true;
                cmd = argv[i];
            } else if (opt == "--delta")
                changes = argv[i];
            else if (opt == "--blank")
                blank = argv[i];
            else if (opt == "--initrd")
                initrd = argv[i];
            else
                throw Error("unknown option");
        }
        if (upon.size() != keys.size() && !(upon.empty() && keys.size() == 1))
            throw Error("Pair each --upon with a --keys argument");
        Image image(argv[1]);
        Boot b = inspect(image, arch);
        std::cerr << b.format << " " << b.detail << "\n";
        if (!b.bootable())
            return 2;
        Disk disk(image, changes);
        if (!custom && !fromHard)
            cmd = b.defaultArgs(disk.writable());
        std::unique_ptr<Image> target, rd;
        std::unique_ptr<Disk> writable;
        if (!blank.empty()) {
            target = std::make_unique<Image>(blank);
            writable = std::make_unique<Disk>(*target, blank + ".delta");
        }
        if (!initrd.empty())
            rd = std::make_unique<Image>(initrd);
        Machine vm(mb);
        if (width)
            vm.display.configure(width, height);
        vm.boot(image, disk, b, writable.get(), fromHard, cmd, rd.get());
        if (!keys.empty() && upon.empty())
            vm.type(keys.front());
        auto t = std::chrono::steady_clock::now();
        u64 last = 0, next = sample;
        while (!vm.stopped && !vm.waiting && vm.steps < limit) {
            vm.setDebug(vm.steps >= trace);
            u64 stop = vm.steps < trace ? std::min(trace, limit) : limit;
            vm.run(unsigned(std::min<u64>(250000, stop - vm.steps)));
            if (sample && vm.steps >= next) {
                std::cerr << "sample " << vm.steps << " ticks=" << vm.ticks << " " << vm.status() << "\n";
                next += sample;
            }
            if (!vm.serial.empty())
                std::cout << vm.serial << std::flush;

            stream += vm.serial;
            vm.serial.clear();
            if (stream.find("Kernel panic - not syncing") != std::string::npos) {
                vm.error = "Guest kernel panic";
                break;
            }
            if (stream.size() > 262144)
                stream.erase(0, stream.size() - 131072);
            // A login program may flush the tty before presenting a shell.
            // Each subsequent prompt must come from newly received output.
            if (sent < upon.size() && stream.find(upon[sent]) != std::string::npos) {
                vm.type(keys[sent++]);
                stream.clear();
            }
            if (sent == upon.size() && !expect.empty() && stream.find(expect) != std::string::npos)
                break;
            if (vm.steps == last && vm.halted)
                break;
            last = vm.steps;
        }
        if (!vm.linuxBoot)
            std::cout << "\n" << vm.screen();
        bool matched = sent == upon.size() && !expect.empty() && stream.find(expect) != std::string::npos;
        std::cerr << (matched             ? "MATCH"
                      : !vm.error.empty() ? "ERROR"
                      : vm.waiting        ? "INPUT"
                      : vm.stopped        ? "STOP"
                      : vm.halted         ? "HALT"
                                          : "LIMIT")
                  << " steps=" << vm.steps << " time="
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() << "s "
                  << vm.error << "\n"
                  << vm.status() << "\n";
        return vm.error.empty() && sent == upon.size() && (expect.empty() || matched) ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 2;
    }
}

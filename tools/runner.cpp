#include "vm.h"
#ifdef LAYER_WHP
#include "whp.h"
#endif
#include <chrono>
#include <cstdio>
#include <iostream>
#include <sstream>
using namespace layer;

// Capture the guest framebuffer itself, without a host window or image libraries.
// Create exclusively: even a mistaken IMAGE == OUTPUT must not truncate a disk.
static void capture(const Display& screen, const std::string& name) {
    std::unique_ptr<std::FILE, decltype(&std::fclose)> out(std::fopen(name.c_str(), "wbx"), std::fclose);
    if (!out)
        throw Error("Cannot create capture. Choose a new output file.");
    if (std::fprintf(out.get(), "P6\n%u %u\n255\n", screen.width(), screen.height()) < 0)
        throw Error("Cannot write capture header");
    Bytes row(screen.width() * 3);
    const auto* pixel = screen.bytes();
    for (unsigned y = 0; y < screen.height(); ++y) {
        for (unsigned x = 0; x < row.size(); x += 3, pixel += 4) {
            row[x] = pixel[2];
            row[x + 1] = pixel[1];
            row[x + 2] = pixel[0];
        }
        if (std::fwrite(row.data(), 1, row.size(), out.get()) != row.size())
            throw Error("Cannot write capture pixels");
    }
    if (std::fclose(out.release()))
        throw Error("Cannot finish capture");
}

int main(int argc, char** argv) {
    try {
        if (argc < 2) {
            std::cerr << "layer-run IMAGE [--ram MiB] [--steps N] [--cmd TEXT] [--trace N] [--keys TEXT] "
                         "[--initrd FILE] [--delta FILE] [--blank FILE] [--disk] [--upon TEXT] [--expect "
                         "TEXT] [--display WIDTHxHEIGHT] [--bits 32|64] [--arch x86|x86_64|arm64] "
                         "[--list] [--entry ID] [--root N] [--maintenance] "
                         "[--cores 1..8] [--jit|--interpret] [--gpu|--gpu3d] [--sample INTERVAL] [--capture FILE.ppm] "
#ifdef LAYER_WHP
                         "[--whp SECONDS] "
#endif
                         "\n";
            return 2;
        }
        u64 limit = 50000000, trace = UINT64_MAX, sample = 0;
        unsigned mb = 128, width = 0, height = 0, arch = Boot::Auto, cores = 1;
        std::string cmd, changes, blank, initrd, expect, stream, entry, screenshot;
        int root = -1;
        bool list = false, maintenance = false,gpu=false,gpu3d=false,jit=true;
#ifdef LAYER_WHP
        unsigned seconds=0;
        bool instructionOptions=false;
#endif
        std::vector<std::string> upon, keys;
        size_t sent = 0;
        bool fromHard = false, custom = false;
        for (int i = 2; i < argc; i++) {
            std::string opt = argv[i];
#ifdef LAYER_WHP
            if(opt=="--whp"){
                if(++i>=argc)throw Error("--whp expects a duration in seconds");
                std::string raw=argv[i];
                if(raw.empty() || raw.size()>5 || raw.find_first_not_of("0123456789")!=std::string::npos ||
                   (seconds=unsigned(std::stoul(raw)))<1 || seconds>86400)
                    throw Error("WHP duration must be 1..86400 seconds");
                continue;
            }
            instructionOptions|=opt=="--steps" || opt=="--trace" || opt=="--sample" ||
                                opt=="--jit" || opt=="--interpret";
#endif
            if(opt=="--gpu"){gpu=true;continue;}
            if(opt=="--gpu3d"){gpu=gpu3d=true;continue;}
            if(opt=="--jit" || opt=="--interpret"){jit=opt=="--jit";continue;}
            if (opt == "--list") {
                list = true;
                continue;
            }
            if (opt == "--maintenance") {
                maintenance = true;
                continue;
            }
            if (opt == "--disk") {
                fromHard = true;
                continue;
            }
            if (++i >= argc)
                throw Error("missing value");
            if (opt == "--entry")
                entry = argv[i];
            else if (opt == "--capture")
                screenshot = argv[i];
            else if (opt == "--root") {
                std::string value(argv[i]);
                if (value.empty() || value.size() > 4 ||
                    value.find_first_not_of("0123456789") != std::string::npos)
                    throw Error("Invalid partition number");
                root = std::stoi(value);
            } else if (opt == "--cores") {
                std::string value(argv[i]);
                if (value.size()!=1 || value[0]<'1' || value[0]>'0'+int(maxCores))
                    throw Error("Expected --cores 1..8");
                cores = unsigned(value[0] - '0');
            } else if (opt == "--ram") {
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
        if (!screenshot.empty() && (!width || list))
            throw Error("--capture requires --display and a booted machine");
#ifdef LAYER_WHP
        if(seconds && (instructionOptions || cores!=1 || list || fromHard || (width&&!gpu)))
            throw Error("--whp requires one x86-64 core, no instruction options, and --gpu for a screen");
#endif
        Image image(argv[1]);
        auto menu = scan(image);
        if (list) {
            std::cout << menu.description() << "\n";
            return menu.entries.empty() ? 2 : 0;
        }
        Boot b = menu.select(arch, entry);
        std::cerr << b.format << " " << b.detail << "\n";
        if (!b.bootable())
            return 2;
        if (root >= 0) {
            if (!b.diskLinux() || fromHard || custom ||
                std::find(menu.roots.begin(), menu.roots.end(), root) == menu.roots.end())
                throw Error("--root requires an available Linux partition without a custom command");
            b.rootPartition = root;
        }
        Disk disk(image, changes);
        if (maintenance) {
            if (!b.diskLinux() || b.initrd.bytes || !initrd.empty() || custom || fromHard)
                throw Error("--maintenance requires direct disk boot without initrd or custom args");
            cmd = b.defaultArgs(false) + " init=/bin/sh";
        } else if (!custom && !fromHard)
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
        vm.setCores(cores);
        if(gpu && (!width || b.kind!=Boot::Kernel || b.arm64 || fromHard))
            throw Error("--gpu requires x86 Linux with --display");
        vm.virtioGpu=gpu;
        vm.graphics3D=gpu3d;
#ifdef LAYER_WHP
        std::unique_ptr<WinCpu> hardware;
        if(seconds){
            if(!b.longKernel || b.arm64)throw Error("--whp requires an x86-64 Linux entry");
            jit=false;
            if(cmd.find("tsc_early_khz=")==std::string::npos)cmd=WinCpu::timerArgument()+cmd;
        }
#endif
        vm.translateBlocks=jit;
        vm.boot(image, disk, b, writable.get(), fromHard, cmd, rd.get());
#ifdef LAYER_WHP
        if(seconds)hardware=std::make_unique<WinCpu>(vm);
#endif
        if (!keys.empty() && upon.empty())
            vm.type(keys.front());
        auto t = std::chrono::steady_clock::now();
        u64 last = 0, next = sample;
        while (!vm.stopped && !vm.waiting && vm.steps < limit) {
#ifdef LAYER_WHP
            if(hardware){
                if(std::chrono::steady_clock::now()-t>=std::chrono::seconds(seconds))break;
                hardware->run(std::chrono::milliseconds(4));
            }else
#endif
            {
                vm.setDebug(vm.steps >= trace);
                u64 stop = vm.steps < trace ? std::min(trace, limit) : limit;
                vm.run(unsigned(std::min<u64>(250000, stop - vm.steps)));
            }
            if (sample && vm.steps >= next) {
                if(gpu)std::cerr<<"virtio-gpu requests="<<vm.gpu().requests()<<" updates="<<vm.gpu().frameCount()<<" errors="<<vm.gpu().errors()<<"\n";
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
        if (!screenshot.empty())
            capture(vm.display, screenshot);
        if (jit && b.longKernel) {
            const auto stats=vm.translationStats();
            std::cerr<<"jit instructions="<<stats.instructions<<" blocks="<<stats.compiled
                     <<" partial="<<stats.misses<<" unavailable="<<stats.unavailable<<"\n";
        }
        if(gpu)std::cerr<<"virtio-gpu requests="<<vm.gpu().requests()<<" updates="<<vm.gpu().frameCount()<<" errors="<<vm.gpu().errors()<<"\n";
        if(auto* r=vm.gpu().renderer()){
            auto s=r->stats();
            std::cerr<<"Layer 3D "<<r->device()<<" batches="<<s.batches<<" draws="<<s.draws<<" vertices="<<s.vertices
                     <<" buffered="<<s.bufferedDraws<<" uploaded="<<s.bufferBytes<<" readbacks="<<s.readbacks
                     <<" textures="<<s.textureBytes<<" subimage="<<s.subImageBytes<<" downloaded="<<s.readbackBytes
                     <<" errors="<<s.errors<<" "<<r->message()<<"\n";
        }
        if (!vm.linuxBoot)
            std::cout << "\n" << vm.screen();
        bool matched = sent == upon.size() && !expect.empty() && stream.find(expect) != std::string::npos;
        std::cerr << (matched             ? "MATCH"
                      : !vm.error.empty() ? "ERROR"
                      : vm.waiting        ? "INPUT"
                      : vm.stopped        ? "STOP"
                      : vm.halted         ? "HALT"
                                          : "LIMIT");
#ifdef LAYER_WHP
        if(hardware)
            std::cerr<<" WHP exits="<<hardware->exits()<<" irq="<<hardware->interrupts()
                     <<" rip=0x"<<std::hex<<hardware->position()<<std::dec;
        else
#endif
            std::cerr<<" steps="<<vm.steps;
        std::cerr << " time="
                  << std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count() << "s "
                  << vm.error << "\n";
#ifdef LAYER_WHP
        if(!hardware)
#endif
            std::cerr<<vm.status()<<"\n";
        return vm.error.empty() && sent == upon.size() && (expect.empty() || matched) ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 2;
    }
}

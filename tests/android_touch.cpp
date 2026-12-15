// Android-x86 guest only. No host input, adb, real device or imported user disk.
#include "vm.h"
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace layer;

int main(int argc, char** argv) {
    try {
        if (argc != 2)
            throw std::runtime_error("Expected the Android-x86 boot.img fixture");
        Image image(argv[1]);
        auto b = inspect(image);
        if (!b.androidX86 || b.format != "ISO" || b.title != "/boot.img")
            throw std::runtime_error("Unexpected Android test image");
        Disk disk(image);
        Machine vm(768);
        vm.translateBlocks = true;
        vm.display.configure(960, 600);
        vm.boot(image, disk, b, nullptr, false, b.defaultArgs(false));
        constexpr u64 second = 19090912;
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(200);
        std::string serial;
        auto pump = [&] {
            vm.run(250000);
            serial += vm.serial;
            vm.serial.clear();
            if (!vm.error.empty() || vm.stopped || vm.waiting || vm.steps > 4500000000ULL ||
                std::chrono::steady_clock::now() > end || serial.size() > 262144)
                throw std::runtime_error("Android guest did not reach the input check: " + vm.error +
                                         "\n" + serial.substr(serial.size() > 800 ? serial.size() - 800 : 0));
        };
        auto wait = [&](const char* marker) {
            while (serial.find(marker) == std::string::npos)
                pump();
        };
        wait("continue booting");
        serial.clear();
        vm.type("modprobe virtio_input\rcat /proc/bus/input/devices\recho Layer'Devices'OK\r");
        wait("LayerDevicesOK");
        const auto touch = serial.find("N: Name=\"Layer Touchscreen\"");
        if (touch == std::string::npos || !vm.directTouch())
            throw std::runtime_error("No virtual touchscreen");
        auto device = serial.substr(touch, serial.find("N: Name=", touch + 1) - touch);
        const auto pos = device.find(" event");
        if (pos == std::string::npos || device.find("B: PROP=2") == std::string::npos)
            throw std::runtime_error("No direct input event node");
        const unsigned number = std::stoul(device.substr(pos + 6));
        if (number > 255)
            throw std::runtime_error("Invalid input node number");
        serial.clear();
        vm.type("echo Layer'Ready'OK; getevent -c 6 /dev/input/event" + std::to_string(number) +
                "; echo Layer'Events'OK\r");
        wait("LayerReadyOK");
        auto start = vm.ticks;
        while (vm.ticks - start < second)
            pump();
        vm.contact(1024, 1024, true);
        start = vm.ticks;
        while (vm.ticks - start < second / 20)
            pump();
        vm.contact(1024, 1024, false);
        wait("LayerEventsOK");
        std::cout << serial << '\n';
        size_t next = 0;
        for (auto token : {"0001 014a 00000001", "0003 0000 00000400", "0003 0001 00000400",
                           "0000 0000 00000000", "0001 014a 00000000", "0000 0000 00000000"}) {
            next = serial.find(token, next);
            if (next == std::string::npos)
                throw std::runtime_error(std::string("Missing Android input event ") + token);
            next += 18;
        }
        std::cout << "Android-x86 guest event" << number << ": touch (1024, 1024) and release OK\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

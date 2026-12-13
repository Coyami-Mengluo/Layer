#include "pointer.h"
#include <algorithm>

namespace layer {
u8 Pointer::pop() {
    if (bytes.empty())
        return 0;
    u8 b = bytes.front();
    bytes.pop_front();
    return b;
}

void Pointer::loopback(u8 value) {
    if (bytes.size() < limit)
        bytes.push_back(value);
}

void Pointer::command(u8 v) {
    if (bytes.size() > limit - 4)
        return;
    // Each accepted byte gets its own ACK, including the two arguments to
    // the TouchKit identification query. Return a PS/2 mouse ID until then.
    bytes.push_back(0xfa);
    const u8 arg = argument;
    argument = 0;
    if (arg == 0xf3) {
        rate = v;
        return;
    }
    if (arg == 0xe8) {
        resolution = v & 3;
        return;
    }
    if (arg == 0x0a && v == 1) {
        argument = 1;
        return;
    }
    if (arg == 1 && v == 'A') {
        tablet = true;
        bytes.insert(bytes.end(), {0x0a, 1, 'A'});
        return;
    }
    switch (v) {
        case 0x0a:
        case 0xe8:
        case 0xf3:
            argument = v;
            break;
        case 0xff:
            tablet = false;
            bytes.push_back(0xaa);
            bytes.push_back(0);
            [[fallthrough]];
        case 0xf6:
            enabled = remote = pressed = false;
            resolution = 2;
            rate = 100;
            break;
        case 0xf5:
            enabled = pressed = false;
            break;
        case 0xf4:
            enabled = true;
            break;
        case 0xf2:
            bytes.push_back(0);
            break;
        case 0xf0:
            remote = true;
            break;
        case 0xea:
            remote = false;
            break;
        case 0xe9:
            bytes.push_back((enabled ? 0x20 : 0) | (remote ? 0x40 : 0));
            bytes.push_back(resolution);
            bytes.push_back(rate);
            break;
        case 0xeb:
            bytes.insert(bytes.end(), {8, 0, 0});
            break;
        case 0xe6:
        case 0xe7:
            break;
        default:
            bytes.back() = 0xfe;
    }
}

bool Pointer::report(int x, int y, bool down) {
    if (!mode() || bytes.size() > limit - 5)
        return false;
    // Leave space for a release even during a high-rate drag.
    if (bytes.size() > limit - 16 && (down || !pressed))
        return false;
    pressed = down;
    if (tablet) {
        x = std::clamp(x, 0, 2047);
        y = std::clamp(y, 0, 2047);
        bytes.push_back(0x80 | u8(down));
        bytes.push_back(x >> 7);
        bytes.push_back(x & 127);
        bytes.push_back(y >> 7);
        bytes.push_back(y & 127);
    } else {
        int dx = std::clamp(x, -255, 255), dy = -std::clamp(y, -255, 255);
        bytes.push_back(8 | u8(down) | (dx < 0 ? 16 : 0) | (dy < 0 ? 32 : 0));
        bytes.push_back(u8(dx));
        bytes.push_back(u8(dy));
    }
    return true;
}
} // namespace layer

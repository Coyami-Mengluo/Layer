#pragma once
#include "media.h"
#include <deque>

namespace layer {
// Second i8042 port: a single-contact PS/2 tablet with a basic mouse fallback.
// Application coordinates are normalized to 0..2047 along each guest axis.
class Pointer {
    friend class Checkpoint;
    std::deque<u8> bytes;
    bool enabled = false, tablet = false, remote = false, pressed = false;
    u8 argument = 0, resolution = 2, rate = 100;
    static constexpr size_t limit = 512;

  public:
    enum { Absent, Relative, Absolute };

    int mode() const { return !enabled || remote ? Absent : tablet ? Absolute : Relative; }

    bool pending() const { return !bytes.empty(); }

    bool held() const { return pressed; }

    u8 pop();
    void loopback(u8 value);
    void command(u8 value);
    bool report(int x, int y, bool down);
};
} // namespace layer

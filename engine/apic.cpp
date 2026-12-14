#include "smp.h"
#include <algorithm>
#include <bit>

namespace layer {
namespace {
int highest(const std::array<u32,8>& list) {
    for (int i=7;i>=0;--i)
        if (list[i])
            return 32*i + 31 - std::countl_zero(list[i]);
    return -1;
}

unsigned divisor(u32 reg) {
    unsigned index = (reg & 3) | ((reg & 8) >> 1);
    return 1u << ((index + 1) & 7);
}
} // namespace

// The local timer oscillator runs at the virtual TSC frequency, 16 cycles
// per bus tick. Round up when a counter would expire between two ticks.
u64 LocalApic::duration(u32 count) const {
    return (u64(count) * divisor(divide) + 15) / 16;
}

u32 LocalApic::read(unsigned id, unsigned offset, u64 now) const {
    if (!enabled || (offset&15))
        return 0;
    if (offset>=0x100 && offset<0x180)
        return service[(offset-0x100)/16];
    if (offset>=0x200 && offset<0x280)
        return pending[(offset-0x200)/16];
    if (offset>=0x320 && offset<=0x370)
        return lvt[(offset-0x320)/16];
    switch (offset) {
        case 0x20: return id<<24;
        case 0x30: return 0x00050014;
        case 0x80: return priority;
        case 0xa0: return std::max(priority, u32(std::max(0,highest(service))) & 0xf0);
        case 0xd0: return logical;
        case 0xe0: return format;
        case 0xf0: return spurious;
        case 0x300: return command;
        case 0x310: return target;
        case 0x380: return initial;
        case 0x390:
            if (!initial || deadline == UINT64_MAX || deadline<=now)
                return 0;
            return u32(std::min<u64>(initial,(deadline-now)*16/divisor(divide)));
        case 0x3e0: return divide;
        default: return 0;
    }
}

void LocalApic::write(unsigned offset, u32 value, u64 now) {
    if (!enabled || (offset & 15))
        return;
    if (offset>=0x320 && offset<=0x370) {
        lvt[(offset-0x320)/16] = value;
        return;
    }
    switch (offset) {
        case 0x80: priority = value & 255; break;
        case 0xb0: {
            int top = highest(service);
            if (top>=0)
                service[top/32] &= ~(1u<<(top%32));
            break;
        }
        case 0xd0: logical = value & 0xff000000; break;
        case 0xe0: format = value | 0x0fffffff; break;
        case 0xf0: spurious = value; break;
        case 0x300: command = value & ~4096u; break;
        case 0x310: target = value & 0xff000000; break;
        case 0x380:
            initial = value;
            deadline = initial ? now + duration(value) : UINT64_MAX;
            break;
        case 0x3e0: {
            u32 left = read(0,0x390,now);
            divide = value&11;
            if (left)
                deadline = now + duration(left);
            break;
        }
    }
}

void LocalApic::post(unsigned vector) {
    if (enabled && vector >= 16 && vector <= 255)
        pending[vector/32] |= 1u<<(vector%32);
}

void LocalApic::poll(u64 now) {
    if (deadline == UINT64_MAX || deadline>now || !initial)
        return;
    if (enabled && (spurious & 256) && !(lvt[0]&65536))
        post(lvt[0]&255);
    if (lvt[0] & (1u<<17)) {
        u64 period = duration(initial);
        deadline += ((now - deadline)/period+1)*period;
    } else
        deadline = UINT64_MAX;
}

int LocalApic::take(bool commit) {
    if (!enabled || !(spurious & 256))
        return -1;
    int top=highest(pending);
    if (top<16 || (top>>4) <= (int(priority)>>4) || (top>>4) <= (highest(service)>>4))
        return -1;
    if (commit) {
        pending[top/32] &= ~(1u<<(top%32));
        service[top/32] |= 1u<<(top%32);
    }
    return top;
}
} // namespace layer

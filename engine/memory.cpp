#include "memory.h"
#include <new>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace layer {
Memory::Memory(unsigned mib) {
    if (mib < 4 || mib > maxMiB)
        throw Error("内存应为 4 至 3072 MiB");
    length = size_t(mib) << 20;
#ifdef _WIN32
    bytes = static_cast<u8*>(VirtualAlloc(nullptr, length, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!bytes)
        throw std::bad_alloc();
#else
    void* p = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        throw std::bad_alloc();
    bytes = static_cast<u8*>(p);
#endif
}

Memory::~Memory() {
#ifdef _WIN32
    VirtualFree(bytes, 0, MEM_RELEASE);
#else
    munmap(bytes, length);
#endif
}
} // namespace layer

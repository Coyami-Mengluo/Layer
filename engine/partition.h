#pragma once
#include "media.h"

namespace layer {
// Locate a kernel in a Linux filesystem inside a disk. A Region can refer to a
// contiguous ISO file or to a list of checked disk extents.
bool findDiskLinux(Disk& disk, Boot& b);
void scanDiskLinux(Disk& disk, BootMenu& menu);
void readRegion(Disk& disk, const Region& data, u64 offset, void* dst, size_t length);
} // namespace layer

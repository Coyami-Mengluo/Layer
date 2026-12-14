#include "native.h"
#include <cstring>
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
bool CodeArena::protect(unsigned offset,bool write) {
#ifdef _WIN32
    DWORD old;
    return VirtualProtect(memory+offset,unit,write?PAGE_READWRITE:PAGE_EXECUTE_READ,&old)!=0;
#else
    return mprotect(memory+offset,unit,PROT_READ|(write?PROT_WRITE:PROT_EXEC))==0;
#endif
}

u64 CodeArena::publish(const u8* bytes,unsigned length){
    if(!length || length>unit || closed>UINT64_MAX-2*unit)return UINT64_MAX;
    if(!memory){
#ifdef _WIN32
        memory=static_cast<u8*>(VirtualAlloc(nullptr,size,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE));
        if(!memory)return UINT64_MAX;
#else
        void* base=mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if(base==MAP_FAILED)return UINT64_MAX;
        memory=static_cast<u8*>(base);
#endif
    }
    if(next+length>closed+unit && !seal())return UINT64_MAX;
    if(next==closed && closed>=size){
        oldest=closed-size+unit;
        if(!protect(index(closed),true))return UINT64_MAX;
    }
    auto start=next;
    std::memcpy(memory+index(start),bytes,length);
    next=(next+length+15)&~u64(15);
    return start;
}

bool CodeArena::seal(){
    if(next==closed)return true;
    if(!protect(index(closed),false))return false;
    auto* dst=memory+index(closed);
    unsigned length=unsigned(next-closed);
#ifdef _WIN32
    if(!FlushInstructionCache(GetCurrentProcess(),dst,length))return false;
#else
    __builtin___clear_cache(reinterpret_cast<char*>(dst),reinterpret_cast<char*>(dst+length));
#endif
    closed+=unit;
    next=closed;
    return true;
}

CodeArena::~CodeArena(){
    if(!memory)return;
#ifdef _WIN32
    VirtualFree(memory,0,MEM_RELEASE);
#else
    munmap(memory,size);
#endif
}
} // namespace layer

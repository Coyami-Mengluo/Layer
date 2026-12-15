#define LAYER_LOCKS
#include "guestSmp.S"
    mov eax,1
    cpuid
    mov esi,ebx
    shr esi,16
    and esi,255
    shr ebx,24
    mov edi,0x40000
    lock inc dword ptr [rdi+128]
wait_all:
    cmp dword ptr [rdi+128],esi
    jne wait_all
    # Two independently updated subwords share one host word. Each
    # participant also owns one byte in the following word.
    mov ecx,2049
again:
    lock inc dword ptr [rdi]
    mov eax,1
    lock xadd dword ptr [rdi+4],eax
    lock inc byte ptr [rdi+rbx+8]
    mov eax,dword ptr [rdi+16]
try_cas:
    lea edx,[rax+1]
    lock cmpxchg dword ptr [rdi+16],edx
    jne try_cas
    stc
    lock adc word ptr [rdi+20],0
    lock bts dword ptr [rdi+24],ebx
    lock btc dword ptr [rdi+28],ebx
    lock add qword ptr [rdi+32],-1
    dec ecx
    jne again
    # XCHG is implicitly locked. Every participant takes and releases
    # the same lock before touching the non-atomic counter.
    mov ecx,128
claim:
    mov eax,1
    xchg dword ptr [rdi+40],eax
    test eax,eax
    jne claim
    inc dword ptr [rdi+44]
    mov dword ptr [rdi+40],0
    dec ecx
    jne claim
    # Exercise the serialized fallback across two words and two pages.
    lock add dword ptr [rdi+63],3
    lock inc dword ptr [rdi+4095]
    cli
    hlt
    jmp worker

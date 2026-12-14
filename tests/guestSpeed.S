# Eight equal jobs with the same total work for every CPU topology.
#define LAYER_SPEED
#include "guestSmp.S"
    mov eax,1
    cpuid
    shr ebx,16
    movzx edi,bl
    shr ebx,8
job:
    mov eax,ebx
    add eax,1234
    mov esi,ebx
    shl esi,13
    add esi,0x40000
    mov ecx,2097152
loop_body:
    mov edx,eax
    shl edx,13
    xor eax,edx
    mov edx,eax
    shr edx,17
    xor eax,edx
    mov edx,eax
    shl edx,5
    xor eax,edx
    mov edx,ecx
    and edx,511
    mov [rsi+rdx*4],eax
    add eax,[rsi+rdx*4+4]
    sub ecx,1
    jne loop_body
    mov [rsi+4096],eax
    add ebx,edi
    cmp ebx,8
    jb job
    cli
    hlt
    jmp job

# Narrow x86_64_virt vector workload. No host SIMD instructions are required.
.intel_syntax noprefix
.code64
.text
.global _start
_start:
    cli
    mov eax,1
    cpuid
    and ecx,0x1c000000
    cmp ecx,0x14000000
    jne fail
    mov rax,cr4
    or eax,0x40600
    mov cr4,rax
    xor ecx,ecx
    xor edx,edx
    mov eax,7
    xsetbv
    xor eax,eax
    xgetbv
    cmp eax,7
    jne fail
    mov eax,0xd
    cpuid
    cmp ebx,832
    jne fail

    vmovdqa ymm14,[rip+source]
    vpshufd ymm1,ymm14,0x1b
    vpaddd ymm13,ymm1,ymm14
    vpslld ymm10,ymm13,8
    vpsrld ymm11,ymm10,4
    vpxor ymm2,ymm11,ymm13
    vinserti128 ymm12,ymm2,xmm14,1
    vmovdqu [0x40103],ymm12
    vpalignr ymm9,ymm14,ymm2,12
    vmovdqa [0x40200],ymm9
    vpshufb ymm8,ymm14,[rip+shuffle]
    vmovdqa [0x40240],ymm8
    mov ebx,0x41000
    mov dword ptr [rbx+464],0x13579bdf
    mov eax,7
    xor edx,edx
    xsave64 [rbx]
    vzeroall
    xrstor64 [rbx]
    mov dword ptr [0x40000],1
wait_check:
    pause
    cmp dword ptr [0x40004],0
    je wait_check
    vmovdqu [0x40143],ymm12
    vmovdqa xmm12,xmm14
    vmovdqa [0x40280],ymm12
    vzeroupper
    vmovdqa [0x402c0],ymm14
    mov rax,0x76543210
    mov r8d,0xffffffff
    andn r9d,eax,r8d
    rorx r10d,r9d,8
    mov [0x40008],r10
    mov dword ptr [0x40000],2
    hlt
fail:
    mov dword ptr [0x40000],-1
    hlt
.p2align 5
source:
    .long 1,2,3,4,5,6,7,8
shuffle:
    .byte 12,8,4,0,128,128,128,128,128,128,128,128,128,128,128,128
    .byte 12,8,4,0,128,128,128,128,128,128,128,128,128,128,128,128

# xAPIC trampoline and shared memory test. The AP starts in 16-bit mode
# at 0700:0000, uses the BSP's identity map, then joins the same 64-bit loop.
.intel_syntax noprefix
.text
.code64
.global _start
_start:
    cli
    cld
#ifdef LAYER_SPEED
    mov eax,1
    cpuid
    bt edx,9
    jnc worker
#endif
    movabs rax, 0x00cf9b000000ffff
    mov [0x508],rax
    mov word ptr [0x600],31
    mov dword ptr [0x602],0x500
    # Supply an identity-mapped MMIO leaf beyond the ordinary 64 MiB RAM.
    mov dword ptr [0x2018],0x6003
    mov dword ptr [0x6fb8],0xfee00083
    lea rsi, [rip + ap]
    mov edi, 0x7000
    mov ecx, offset stub_bytes
    rep movsb
    mov ebp, 0xfee00000
    mov dword ptr [rbp + 0xf0], 0x1ff
    mov dword ptr [rbp + 0x300], 0xc4500
    mov dword ptr [rbp + 0x300], 0xc4607
    jmp worker

.code16
ap:
    cli
    xor ax,ax
    mov ds,ax
    lgdt [0x600]
    mov eax,cr0
    or eax,1
    mov cr0,eax
    .byte 0xea
    .word 0x7000 + (protected - ap)
    .word 8
.code32
protected:
    mov ax,24
    mov ds,ax
    mov ss,ax
    mov eax,32
    mov cr4,eax
    mov eax,0x1000
    mov cr3,eax
    mov ecx,0xc0000080
    mov eax,256
    xor edx,edx
    wrmsr
    mov eax,0x80000011
    mov cr0,eax
    .byte 0xea
    .long worker
    .word 16
.set stub_bytes, . - ap

.code64
worker:
#if !defined(LAYER_SPEED) && !defined(LAYER_LOCKS)
    mov eax,1
    cpuid
    shr ebx,24
    mov edi,0x40000
    lea rsi,[rdi+rbx*8+8]
    mov ecx,2048
count:
    lock inc dword ptr [rdi]
    inc qword ptr [rsi]
    mov eax,32
delay:
    dec eax
    jne delay
    dec ecx
    jne count
    lock inc dword ptr [rdi+4]
    cli
    hlt
    jmp worker
#endif

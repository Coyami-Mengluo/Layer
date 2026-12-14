# A freestanding 64-bit instruction test, entered at 0x100200.
.intel_syntax noprefix
.code64
.text
.global _start
_start:
    cli
    cld
    mov rsp,0x8fff0
    cmp rsi,0x90000
    jne failed
    lgdt [rip+pointer]
    push 8
    lea rax,[rip+legacy]
    push rax
    retfq
.code32
legacy:
    mov eax,cr0
    btr eax,31
    mov cr0,eax
    push 16
    mov ecx,offset resume
    push ecx
    bts eax,31
    mov cr0,eax
    retf
.code64
resume:
    .byte 0x66,0x66,0x48
    call verify_stack
    jmp after_call
verify_stack:
    ret
after_call:
    cmp rsp,0x8fff0
    jne failed
    mov eax,1
    cpuid
    bt edx,19
    jnc failed
    cmp bh,8
    jne failed
    mov dword ptr [rsp - 64],0x1234
    clflush byte ptr [rsp - 64]
    cmp dword ptr [rsp - 64],0x1234
    jne failed
    call across_page
    movabs rdx,0x8877665544332211
    cmp rax,rdx
    jne failed
    call patch_me
    cmp eax,1
    jne failed
    mov dword ptr [rip + patch_me + 1],7
    call patch_me
    cmp eax,7
    jne failed
    movabs r12,0x12345678abcdef01
    mov r15,r12
    push r15
    pop r10
    cmp r10,r12
    jne failed
    mov rax,r10
    bswap rax
    movabs rdx,0x01efcdab78563412
    cmp rax,rdx
    jne failed
    mov rdi,0x3ffffc
    mov [rdi],r12            # spans two virtual pages
    mov r8,[rdi]
    cmp r8,r12
    jne failed
    mov rax,-17
    cqo
    mov r9,5
    idiv r9
    cmp rax,-3
    jne failed
    cmp rdx,-2
    jne failed
    mov ecx,65
    mov r11,1
    shl r11,cl
    cmp r11,2
    jne failed
    bts r11,63
    jnc bitok
    jmp failed
bitok:
    bt r11,63
    jnc failed
    mov ecx,5
    mov dword ptr [rdi],10
    lock xadd [rdi],ecx
    cmp ecx,10
    jne failed
    cmp dword ptr [rdi],15
    jne failed
    movd xmm0,ecx
    punpckldq xmm0,xmm0
    punpcklqdq xmm0,xmm0
    paddd xmm0,xmm0
    movdqu [rdi],xmm0
    cmp dword ptr [rdi+12],20
    jne failed
    pxor xmm1,xmm1
    pcmpeqb xmm1,xmm1
    pmovmskb ecx,xmm1
    cmp ecx,65535
    jne failed
    psrldq xmm1,7
    pmovmskb ecx,xmm1
    cmp ecx,511
    jne failed
    mov eax,-38
    cvtsi2sd xmm8,eax
    addsd xmm8,xmm8
    cvttsd2si eax,xmm8
    cmp eax,-76
    jne failed
    fninit
    fld1
    fld1
    faddp st(1),st
    fxsave64 [rdi+4]
    fninit
    pxor xmm8,xmm8
    fxrstor64 [rdi+4]
    fistp dword ptr [rdi]
    cmp dword ptr [rdi],2
    jne failed
    cvttsd2si eax,xmm8
    cmp eax,-76
    jne failed
    mov eax,17
    cvtsi2sd xmm9,eax
    unpcklpd xmm9,xmm9
    haddpd xmm9,xmm9
    cvttsd2si eax,xmm9
    cmp eax,34
    jne failed
    mov eax,0x40900000
    movd xmm9,eax
    roundss xmm10,xmm9,0
    cvttss2si eax,xmm10
    cmp eax,4
    jne failed
    movabs rdx,0x3837363534333231
    mov eax,-1
    crc32 rax,rdx
    mov dl,57
    crc32 eax,dl
    not eax
    cmp eax,0xe3069283
    jne failed
    movabs rax,0xff00000000000011
    popcnt r9,rax
    cmp r9,10
    jne failed
    pxor xmm8,xmm8
    pinsrb xmm8,eax,4
    pmovsxbw xmm9,xmm8
    pextrw eax,xmm9,4
    cmp eax,17
    jne failed
    pxor xmm10,xmm10
    ptest xmm9,xmm10
    jnz failed
    jnc failed
    # Enter a flat 32-bit context via IRETQ and come back through SYSENTER.
    mov ecx,0x174
    xor edx,edx
    mov eax,16
    wrmsr
    inc ecx
    mov eax,0x8fff0
    wrmsr
    inc ecx
    lea rax,[rip+from_compat]
    wrmsr
    mov ecx,0xc0000101
    mov eax,0x8080
    wrmsr
    mov dword ptr [0x8078],0x6a3c
    push 24
    push 0x8f000
    push 2
    push 8
    lea rax,[rip+compat_task]
    push rax
    iretq
.code32
compat_task:
    mov edx,-8
    mov eax,gs:[edx]
    inc eax
    pushad
    xor eax,eax
    popad
    push eax
    pop ebx
    sysenter
.code64
from_compat:
    cmp rbx,0x6a3d
    jne failed
    cmp rsp,0x8fff0
    jne failed
    lea rsi,[rip+passed]
    jmp output
failed:
    lea rsi,[rip+error]
output:
    mov dx,0x3f8
again:
    lodsb
    test al,al
    jz done
    out dx,al
    jmp again
done:
    hlt
passed: .asciz "LAYER64 OK"
error: .asciz "LAYER64 FAILED"
.balign 8
gdt:
    .quad 0,0x00cf9b000000ffff,0x00af9b000000ffff,0x00cf93000000ffff
pointer:
    .word 31
    .quad gdt
patch_me:
    mov eax,1
    ret
# The entry is 512 bytes above the start of the first payload page.
.org 4092 - 512
across_page:
    movabs rax,0x8877665544332211
    ret

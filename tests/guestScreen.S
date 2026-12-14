# Test the scanout path without a guest display driver. The four corners
# catch swapped channels and upside-down frames. A moving line exercises
# dirty-row updates and a compute loop makes translation stats observable.
.intel_syntax noprefix
.code64
.text
.global _start
_start:
    cli
    cld
    cmp byte ptr [rsi+0xf],0x23
    jne fail
    movzx r12d,word ptr [rsi+0x12]
    movzx r13d,word ptr [rsi+0x14]
    mov r14d,dword ptr [rsi+0x18]
    mov dword ptr [0x2018],0x6003
    mov ecx,5
    mov eax,0xe0000083
    mov edi,0x6800
1:
    stosq
    add eax,0x200000
    loop 1b
    mov rdi,r14
    xor ebx,ebx
2:
    mov ebp,0xde5949
    mov edx,0x41ac79
    lea eax,[rbx+rbx]
    cmp eax,r13d
    jb 3f
    mov ebp,0x416ed8
    mov edx,0xf6b948
3:
    mov ecx,r12d
    shr ecx,1
    mov eax,ebp
    rep stosd
    mov ecx,r12d
    inc ecx
    shr ecx,1
    mov eax,edx
    rep stosd
    inc ebx
    cmp ebx,r13d
    jb 2b
    mov dx,0x3f8
    mov al,'V'
    out dx,al
    xor ebx,ebx
4:
    mov rdi,r14
    mov eax,ebx
    imul eax,r12d
    lea rdi,[rdi+rax*4]
    mov edx,0x41ac79
    mov eax,0xde5949
    lea ecx,[rbx+rbx]
    cmp ecx,r13d
    jb 5f
    mov edx,0xf6b948
    mov eax,0x416ed8
5:
    mov ecx,r12d
    shr ecx,1
    rep stosd
    mov ecx,r12d
    inc ecx
    shr ecx,1
    mov eax,edx
    rep stosd
    inc ebx
    cmp ebx,r13d
    jb 6f
    mov rdi,r14
    xor ebx,ebx
6:
    mov ecx,r12d
    mov eax,0xf1f9ff
    rep stosd
    mov ecx,800000
7:
    add r8d,ecx
    xor r9d,r8d
    sub ecx,1
    jnz 7b
    jmp 4b
fail:
    mov dx,0x3f8
    mov al,'!'
    out dx,al
    hlt

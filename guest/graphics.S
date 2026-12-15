# Bare-metal x86-64 client of Layer's PCI VirtIO GPU. All requests are
# generated from guest/tiles.py and embedded alongside this driver.
.intel_syntax noprefix
.code64
.text
.global _start
_start:
    cli
    cld
    mov esp,0x180000
    mov dword ptr [0x2018],0x6003
    mov dword ptr [0x6480],0xd2000083
    mov ebx,0xd2000000
    mov byte ptr [rbx+20],3
    mov dword ptr [rbx],0
    test byte ptr [rbx+4],1
    jz fail
    mov dword ptr [rbx+8],0
    mov dword ptr [rbx+12],3
    mov dword ptr [rbx+8],1
    mov dword ptr [rbx+12],1
    mov byte ptr [rbx+20],11
    mov word ptr [rbx+22],0
    mov word ptr [rbx+24],8
    mov dword ptr [rbx+32],0x200000
    mov dword ptr [rbx+40],0x201000
    mov dword ptr [rbx+48],0x202000
    mov word ptr [rbx+28],1
    mov byte ptr [rbx+20],15
    mov dword ptr [0x20000c],0x10001
    mov dword ptr [0x200010],0x204000
    mov dword ptr [0x200018],1056
    mov dword ptr [0x20001c],2
    lea rsi,[rip+packets]
    call batch
    # Next batch begins with a uniform update, then drawing and flush.
    mov r12,rsi
    call batch
    mov r13,rsi
    mov dx,0x3f8
    mov al,'3'
    out dx,al
    mov al,'D'
    out dx,al
    mov al,10
    out dx,al
#ifdef LAYER_TIMER
    # An ordinary 8254 timer drives the interactive demo. The guest
    # sleeps between frames even on hosts with very different CPUs.
    lea rax,[rip+tick]
    mov word ptr [0x8200],ax
    mov word ptr [0x8202],16
    mov word ptr [0x8204],0x8e00
    shr rax,16
    mov word ptr [0x8206],ax
    mov qword ptr [0x8208],0
    lidt [rip+table]
    mov al,0x11
    out 0x20,al
    mov al,0x20
    out 0x21,al
    mov al,4
    out 0x21,al
    mov al,1
    out 0x21,al
    mov al,0xfe
    out 0x21,al
    mov al,0x34
    out 0x43,al
    mov eax,19886
    out 0x40,al
    mov al,ah
    out 0x40,al
#endif
restart:
    mov r14d,dword ptr [r13]
    lea r15,[r13+4]
frame:
#ifdef LAYER_TIMER
    sti
    hlt
    cli
#else
    mov ecx,dword ptr [r13+4]
delay:
    test ecx,ecx
    jz next
    sub ecx,1
    jmp delay
next:
#endif
    # len + header + submit size + command + stage + index
    lea rdi,[r12+48]
    lea rsi,[r15+4]
    mov ecx,20
    rep movsd
    add r15,80
    mov rsi,r12
    call batch
    dec r14d
    jnz frame
    jmp restart

batch:
    lodsd
    test eax,eax
    jz done
    mov dword ptr [0x200000],esi
    mov dword ptr [0x200008],eax
    add rsi,rax
    mov dword ptr [0x204000],0
    inc word ptr [0x201002]
    mov word ptr [rbx+0x100],0
    mov al,byte ptr [rbx+0x200]
    cmp dword ptr [0x204000],0x1100
    je batch
fail:
    mov dx,0x3f8
    mov al,'!'
    out dx,al
    hlt
done:
    ret
#ifdef LAYER_TIMER
tick:
    push rax
    mov al,0x20
    out 0x20,al
    pop rax
    iretq
table:
    .word 0xfff
    .quad 0x8000
#endif
packets:

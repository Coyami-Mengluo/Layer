# Layer Lab / x86-64. The first two sectors provide a boot-protocol header.
# The 64-bit entry point receives the E820 map through RSI. All input and
# output is via COM1. There are no calls to Android or to the host runtime.
.intel_syntax noprefix
.code64
.text
.org 0x1f1
.byte 1
.org 0x1fe
.word 0xaa55
.byte 0xeb, 0x7f
.ascii "HdrS"
.word 0x20c
.org 0x211
.byte 1
.org 0x236
.word 1
.org 0x600
.global _start
_start:
    cli
    cld
    mov rsp, 0x8fff0
    mov r15, rsi
    call setup
home:
    lea rsi, [rip + greeting]
    call write
    call info
    lea rsi, [rip + help]
    call write
prompt:
    lea rsi, [rip + prefix]
    call write
    xor r12d, r12d
    lea r13, [rip + line]
receive:
    cli
    mov dx, 0x3fd
    in al, dx
    test al, 1
    jnz available
    sti
    hlt
    jmp receive
available:
    mov dx, 0x3f8
    in al, dx
    cmp al, 13
    je enter
    cmp al, 10
    je enter
    cmp al, 8
    je erase
    cmp al, 127
    je erase
    cmp al, 32
    jb receive
    cmp al, 126
    ja receive
    cmp r12d, 69
    jae receive
    mov [r13+r12], al
    inc r12d
    out dx, al
    jmp receive
erase:
    test r12d, r12d
    jz receive
    dec r12d
    lea rsi, [rip + back]
    call write
    jmp receive
enter:
    mov byte ptr [r13+r12], 0
    call newline
    mov rdi, r13
    call spaces
    mov rbx, rdi
    cmp byte ptr [rbx], 0
    je prompt
    lea rsi, [rip + keywords]
next_command:
    cmp byte ptr [rsi], 0
    je unknown
    mov rdi, rbx
compare:
    lodsb
    test al, al
    je boundary
    cmp al, [rdi]
    jne skip
    inc rdi
    jmp compare
skip:
    lodsb
    test al, al
    jne skip
next_keyword:
    add rsi, 8
    jmp next_command
boundary:
    cmp byte ptr [rdi], 32
    ja next_keyword
    call spaces
    call qword ptr [rsi]
    jmp prompt
unknown:
    lea rsi, [rip + hint]
    call write
    jmp prompt
spaces:
    cmp byte ptr [rdi], 32
    jne end_spaces
    inc rdi
    jmp spaces
end_spaces:
    ret
echo:
    mov rsi, rdi
    call write
    jmp newline
show_help:
    lea rsi, [rip + help]
    jmp write
clear:
    lea rsi, [rip + fresh]
    jmp write
exit:
    mov dx, 0x604
    mov ax, 0x2000
    out dx, ax
    hlt
    jmp exit

# Compute the highest usable address from E820, including the conventional
# memory hole. Read actual architecture bits instead of printing a host label.
info:
    xor r8d, r8d
    movzx ecx, byte ptr [r15 + 0x1e8]
    lea rdi, [r15 + 0x2d0]
map:
    test ecx, ecx
    jz report
    cmp dword ptr [rdi+16], 1
    jne next_range
    mov rax, [rdi]
    add rax, [rdi+8]
    cmp rax, r8
    cmova r8, rax
next_range:
    add rdi, 20
    dec ecx
    jmp map
report:
    mov eax, 0x80000001
    cpuid
    bt edx, 29
    jnc no_long
    lea rsi, [rip + arch]
    call write
    mov rax, r8
    shr rax, 20
    call print_integer
    lea rsi, [rip + unit]
    jmp write
no_long:
    lea rsi, [rip + unsupported]
    jmp write

add_numbers:
    call integer
    jc invalid
    cmp byte ptr [rdi], 32
    jne invalid
    mov r9, rax
    call spaces
    call integer
    jc invalid
    call spaces
    cmp byte ptr [rdi], 0
    jne invalid
    add rax, r9
    jc invalid
    call print_integer
    jmp newline
invalid:
    lea rsi, [rip + invalid_sum]
    jmp write

# Read a decimal unsigned integer, returning CF on missing digits or overflow.
integer:
    xor eax, eax
    mov ecx, 10
    mov r10, rdi
digit:
    movzx r8d, byte ptr [rdi]
    sub r8d, 48
    cmp r8d, 9
    ja end_digits
    mul rcx
    jc out_of_range
    add rax, r8
    jc out_of_range
    inc rdi
    jmp digit
end_digits:
    cmp rdi, r10
    je out_of_range
    clc
    ret
out_of_range:
    stc
    ret
print_integer:
    lea rsi, [rip + number + 20]
    mov byte ptr [rsi], 0
    mov ecx, 10
more:
    xor edx, edx
    div rcx
    add dl, 48
    dec rsi
    mov [rsi], dl
    test rax, rax
    jnz more
    jmp write
newline:
    lea rsi, [rip + crlf]
write:
    mov dx, 0x3f8
output:
    lodsb
    test al, al
    je done
    out dx, al
    jmp output
done:
    ret

# IRQ4 wakes HLT. Mask the other sources and let the main loop drain the FIFO.
setup:
    lea rax, [rip + interrupt]
    mov word ptr [rip + gate], ax
    shr rax, 16
    mov word ptr [rip + gate + 6], ax
    lidt [rip + idtr]
    mov al, 0x11
    out 0x20, al
    mov al, 0x20
    out 0x21, al
    mov al, 4
    out 0x21, al
    mov al, 1
    out 0x21, al
    mov al, 0xef
    out 0x21, al
    mov dx, 0x3fb
    mov al, 3
    out dx, al
    mov dx, 0x3f9
    mov al, 1
    out dx, al
    ret
interrupt:
    push rax
    mov al, 0x20
    out 0x20, al
    pop rax
    iretq

greeting:    .asciz "\033[2J\033[H\r\n  \033[96mLayer Lab\033[0m\r\n"
arch:        .asciz "  x86-64    /    "
unit:        .asciz " MiB RAM    /    COM1\r\n"
unsupported: .asciz "  CPU mode unavailable.\r\n"
help:        .asciz "\r\n  info    add A B    echo TEXT    clear    help    exit\r\n  Try: add 4294967296 1\r\n"
prefix:      .asciz "\r\n  \033[96m>\033[0m "
hint:        .asciz "Type help for commands.\r\n"
invalid_sum: .asciz "Use two unsigned integers with a 64-bit sum.\r\n"
back:        .asciz "\b \b"
crlf:        .asciz "\r\n"
fresh:       .asciz "\033[2J\033[H"
keywords:
    .asciz "info"
    .quad info
    .asciz "add"
    .quad add_numbers
    .asciz "echo"
    .quad echo
    .asciz "help"
    .quad show_help
    .asciz "clear"
    .quad clear
    .asciz "exit"
    .quad exit
    .byte 0
line:   .zero 72
number: .zero 21
idtr:
    .word 37 * 16 - 1
    .quad idt
.balign 16
idt:    .zero 36 * 16
gate:
    .word 0, 0x10, 0x8e00, 0
    .quad 0
.org 4096

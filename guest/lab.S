# Layer Lab. A real boot sector and a small 16-bit display / keyboard diagnostic.
# Uses only the virtual machine's BIOS. No host shortcuts or external assets.
.intel_syntax noprefix
.code16
.section .text
.global _start
_start:
    cli
    xor ax, ax
    mov ds, ax
    mov ss, ax
    mov sp, 0x7c00
    mov es, ax
    sti
    cld
    mov bx, 0x7e00
    mov ax, 0x0206
    mov cx, 2
    mov dh, 0
    int 0x13
    jc fault
    jmp home
fault:
    int 0x18
.org 510
.word 0xaa55
home:
    mov ax, 3
    int 0x10
    mov ax, 0xb800
    mov es, ax
    xor di, di
    mov cx, 2000
    mov ax, 0x1720
    rep stosw
    mov di, 2*(80*4+9)
    mov si, offset brand
    mov ah, 0x1b
    call draw
    mov di, 2*(80*7+9)
    mov si, offset title
    mov ah, 0x1f
    call draw
    mov di, 2*(80*9+9)
    mov si, offset start
    mov ah, 0x17
    call draw
    mov di, 2*(80*13+9)
    mov si, offset lines
    mov ah, 0x1f
    call draw
    mov di, 2*(80*15+9)
    mov si, offset line2
    call draw
    mov di, 2*(80*17+9)
    mov si, offset line3
    call draw
    mov dx, 0x1409
    mov ax, 0x0200
    xor bx,bx
    int 0x10
    mov si, offset prompt
    call print
read:
    xor ax,ax
    int 0x16
    cmp al, 27
    je exit
    cmp al, 13
    je visual
    cmp al, 8
    je back
    cmp al, 32
    jb read
    mov ah, 0x0e
    int 0x10
    jmp read
back:
    mov si, offset erase
    call print
    jmp read
exit:
    mov ax,3
    int 0x10
    int 0x20
draw:
    lodsb
    or al, al
    jz done
    stosw
    jmp draw
print:
    lodsb
    or al, al
    jz done
    mov ah, 14
    int 0x10
    jmp print
done:
    ret
visual:
    mov ax, 0x13
    int 0x10
    mov ax, 0xa000
    mov es, ax
    xor di, di
    xor cx,cx
yline:
    xor bx,bx
xline:
    mov ax,bx
    sub ax,160
    jns right
    neg ax
right:
    mov dx,ax
    shr ax,1
    add ax,cx
    mov si,ax
    mov ax,cx
    sub ax,100
    jns below
    neg ax
below:
    add ax,ax
    add ax,dx
    cmp ax,108
    ja out
    shl ax,1
    add ax,96
    jmp pixel
out:
    mov ax,si
pixel:
    stosb
    inc bx
    cmp bx,320
    jb xline
    inc cx
    cmp cx,200
    jb yline
    xor bx,bx
cycle:
    mov dx,0x3c8
    xor ax,ax
    out dx,al
    inc dx
    mov cx,256
colors:
    mov al,cl
    add al,bl
    call channel
    add al,53
    call channel
    add al,53
    call channel
    loop colors
    # Static color test. No time-based color cycling or flashing.
leaveVisual:
    xor ax,ax
    int 0x16
    jmp home
channel:
    push ax
    test al,128
    jz bright
    not al
bright:
    shr al,1
    out dx,al
    pop ax
    ret
brand: .asciz "L A Y E R   /   L A B"
title: .asciz "Your virtual machine is running."
start: .asciz "x86 real mode    /    BIOS    /    1.44 MB"
lines: .asciz "Type      Test the keyboard"
line2: .asciz "Enter     Open the color display"
line3: .asciz "Esc       Power off"
prompt: .asciz "> "
erase: .asciz "\b \b"
.org 3584

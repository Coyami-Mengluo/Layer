// Layer Lab for AArch64. Raw, position-independent Linux Image entry at EL1.
// The guest uses the FDT, PL011, GICv2 and PSCI exposed by the virtual board.
.section .text
.global _start
_start:
    b begin
    .word 0
    .quad 0
    .quad 4096
    .quad 2
    .quad 0,0,0
    .ascii "ARM\x64"
    .word 0

begin:
    adr x1, top
    mov sp, x1
    mov x20, #0x09000000
    mov x21, #0x08000000
    mov w1, #1
    str w1, [x21]                   // GICD_CTLR
    mov w1, #2
    str w1, [x21,#0x104]            // SPI 33
    add x21, x21, #16, lsl #12
    mov w1, #255
    str w1, [x21,#4]
    mov w1, #1
    str w1, [x21]
    mov w1, #16
    str w1, [x20,#0x38]             // PL011 RX interrupt
    bl memory
    mov x21, x0
    adr x0, welcome
    bl puts
    bl info
prompt:
    adr x0, mark
    bl puts
    adr x22, line
    mov x23, xzr
read:
    ldr w0, [x20,#0x18]
    tbz w0, #4, received
    wfi
    b read
received:
    ldr w0, [x20]
    and w0, w0, #255
    cmp w0, #13
    b.eq submit
    cmp w0, #10
    b.eq submit
    cmp w0, #8
    b.eq erase
    cmp w0, #127
    b.eq erase
    cmp w0, #32
    b.lo read
    cmp x23, #127
    b.hs read
    strb w0, [x22,x23]
    add x23, x23, #1
    str w0, [x20]
    b read
erase:
    cbz x23, read
    sub x23, x23, #1
    adr x0, back
    bl puts
    b read
submit:
    strb wzr, [x22,x23]
    adr x0, newline
    bl puts
    cbz x23, prompt
    adr x0, infoCmd
    bl match
    cbnz x0, show
    adr x0, addCmd
    bl match
    cbnz x0, sum
    adr x0, echoCmd
    bl match
    cbnz x0, print
    adr x0, clearCmd
    bl match
    cbnz x0, clear
    adr x0, exitCmd
    bl match
    cbnz x0, power
    adr x0, help
    bl puts
    b prompt
show:
    bl info
    b prompt
sum:
    bl parse
    cbz w2, usage
    mov x24, x1
    bl parse
    cbz w2, usage
    ldrb w2,[x0]
    cbnz w2, usage
    add x0, x1, x24
    bl number
    adr x0, newline
    bl puts
    b prompt
usage:
    adr x0, syntax
    bl puts
    b prompt
print:
    bl puts
    adr x0, newline
    bl puts
    b prompt
clear:
    adr x0, cls
    bl puts
    b prompt
power:
    adr x0, bye
    bl puts
    mov w0, #0x84000000
    add w0, w0, #8
    hvc #0
1:  wfi
    b 1b

// Return a pointer to the first argument or zero on a different command.
match:
    mov x1, x22
1:  ldrb w2,[x0],#1
    cbz w2, 2f
    ldrb w3,[x1],#1
    cmp w2,w3
    b.eq 1b
    mov x0, xzr
    ret
2:  ldrb w2,[x1]
    cbz w2, 3f
    cmp w2,#32
    b.ne 4f
5:  add x1,x1,#1
    ldrb w2,[x1]
    cmp w2,#32
    b.eq 5b
3:  mov x0,x1
    ret
4:  mov x0,xzr
    ret

// Decimal arithmetic is modulo 2^64, the same as the x86-64 guest.
parse:
    mov x1, xzr
    mov w2, wzr
    mov x4, #10
1:  ldrb w3,[x0]
    sub w3,w3,#48
    cmp w3,#9
    b.hi 2f
    madd x1,x1,x4,x3
    add w2,w2,#1
    add x0,x0,#1
    b 1b
2:  ldrb w3,[x0]
    cmp w3,#32
    b.ne 3f
    add x0,x0,#1
    b 2b
3:  ret

number:
    adr x1, digits
    mov x2, #10
1:  udiv x3,x0,x2
    msub x4,x3,x2,x0
    add w4,w4,#48
    strb w4,[x1,#-1]!
    mov x0,x3
    cbnz x0,1b
    mov x0,x1
    b puts

info:
    stp x29,x30,[sp,#-16]!
    adr x0, mode
    bl puts
    mov x0,x21
    bl number
    adr x0, suffix
    bl puts
    ldp x29,x30,[sp],#16
    ret
puts:
1:  ldrb w1,[x0],#1
    cbz w1,2f
    str w1,[x20]
    b 1b
2:  ret

// Scan the FDT structure block for the board's 64-bit RAM base and size.
memory:
    ldr w1,[x0,#8]
    ldr w2,[x0,#36]
    rev w1,w1
    rev w2,w2
    add x1,x0,x1
    add x2,x1,x2
1:  add x3,x1,#16
    cmp x3,x2
    b.hi 3f
    ldp w3,w4,[x1]
    ldp w5,w6,[x1,#8]
    add x1,x1,#4
    orr w3,w3,w5
    cbnz w3,1b
    cmp w4,#64
    b.ne 1b
    rev w0,w6
    lsr w0,w0,#20
    ret
3:  mov x0,xzr
    ret

welcome: .asciz "Layer Lab  /  ARM64\r\nType help for commands.\r\n\r\n"
mode: .asciz "AArch64  /  EL1  /  "
suffix: .asciz " MiB\r\n"
help: .asciz "info   add A B   echo TEXT   clear   exit\r\n"
syntax: .asciz "Usage: add 4294967296 1\r\n"
mark: .asciz "arm64 > "
back: .asciz "\b \b"
newline: .asciz "\r\n"
cls: .asciz "\033[2J\033[H"
bye: .asciz "Power off\r\n"
infoCmd: .asciz "info"
exitCmd: .asciz "exit"
addCmd: .asciz "add"
echoCmd: .asciz "echo"
clearCmd: .asciz "clear"
line: .space 128
.space 24
digits: .byte 0
.org 4096
top:

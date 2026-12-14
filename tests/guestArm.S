// A small Linux Image-shaped test program, entirely position independent.
// Exercises AArch64 instructions used during Linux startup and by the installer.
.section .text
.global _start
_start:
    b start
    .word 0
    .quad 0, 0x3000, 2
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .word 0
start:
    mov x20, #0x09000000
    mov w19, #'1'
    mrs x1, CurrentEL
    cmp x1, #4
    b.ne fail
    ldr w1, [x0]
    rev w1, w1
    ldr w2, =0xd00dfeed
    cmp w1, w2
    b.ne fail

    // SIMD arithmetic, including a high lane distinct from its low neighbor.
    mov w19, #'2'
    fmov v0.2d, #8.0
    mov x1, #12
    scvtf d1, x1
    ins v0.d[1], v1.d[0]
    fmov v2.2d, #2.0
    fdiv v3.2d, v0.2d, v2.2d
    faddp d4, v3.2d
    fcvtzs x4, d4
    cmp x4, #10
    b.ne fail
    movi v5.4s, #3
    mla v5.4s, v5.4s, v5.4s
    addv s6, v5.4s
    fmov w5, s6
    cmp w5, #48
    b.ne fail
    movi v6.16b, #255
    uaddlp v7.8h, v6.16b
    umov w5, v7.h[7]
    cmp w5, #510
    b.ne fail
    mov x5, #-41
    fmov d9, x5
    scvtf d9, d9
    fadd d9, d9, d4
    fcvtzs d10, d9
    fmov x5, d10
    cmn x5, #31
    b.ne fail
    mov w5, #0x80000000
    fmov s9, w5
    ucvtf s9, s9
    fcvtzu s10, s9
    fmov w6, s10
    cmp w5, w6
    b.ne fail

    // Scalar instructions must clear the upper lane. Cover the sign,
    // widening and rounding cases used in 64-bit userspace.
    mov w19, #'S'
    movi v8.16b, #255
    cmeq d8, d8, d8
    umov x7, v8.d[1]
    cbnz x7, fail
    cmgt d9, d8, #0
    fmov x7, d9
    cbnz x7, fail
    cmlt d9, d8, #0
    fmov x7, d9
    cmn x7, #1
    b.ne fail
    add d9, d9, d8
    sub d9, d9, d8
    shl d9, d9, #3
    fmov x7, d9
    cmn x7, #8
    b.ne fail
    movi v8.8h, #13
    movi v9.16b, #255
    saddw v10.8h, v8.8h, v9.8b
    saddlv s11, v10.8h
    fmov w7, s11
    cmp w7, #96
    b.ne fail
    ssubw2 v10.8h, v8.8h, v9.16b
    uaddlv s11, v10.8h
    fmov w7, s11
    cmp w7, #112
    b.ne fail
    movi v10.8h, #0
    mov w7, #123
    ins v10.h[1], w7
    rev32 v11.8h, v10.8h
    umov w7, v11.h[0]
    cmp w7, #123
    b.ne fail
    fmov d8, #2.5
    fmov d9, #-1.0
    fabd d10, d9, d8
    fcvtns x7, d10
    cmp x7, #4
    b.ne fail
    frintn d10, d8
    fcvtzu x7, d10
    cmp x7, #2
    b.ne fail
    frinta d10, d8
    fcvtzs x7, d10
    cmp x7, #3
    b.ne fail
    fmov d8, #-2.5
    fcvtms x7, d8
    cmn x7, #3
    b.ne fail
    fcvtps x7, d8
    cmn x7, #2
    b.ne fail

    // Program a match one second from now. The host test takes a checkpoint
    // in the middle of this wait and restores the remaining interval.
    mov w19, #'R'
    ldr x6, =0x09010000
    ldr w7, [x6,#0xfe0]
    cmp w7, #0x31
    b.ne fail
    ldr w7, [x6]
    cbz w7, fail
    mov w7, #42
    str w7, [x6,#8]
    mov w7, #43
    str w7, [x6,#4]
    mov w8, #1
    str w8, [x6,#16]
    ldr w9, [x6,#24]
    cbnz w9, fail
    mov w10, #102
1:
    wfi
    subs w10, w10, #1
    b.ne 1b
    ldr w9, [x6]
    cmp w9, w7
    b.ne fail
    ldr w9, [x6,#24]
    cmp w9, w8
    b.ne fail
    str w8, [x6,#28]
    ldr w9, [x6,#20]
    cbnz w9, fail

    // RAM and the framebuffer are disjoint even though both use ordinary
    // loads/stores. Cross a page with one unaligned store.
    mov w19, #'3'
    mov x6, #0x20000000
    ldr x7, =0x1122334455667788
    add x6, x6, #4093
    str x7, [x6]
    ldr x8, [x6]
    cmp x7, x8
    b.ne fail
    ldr x6, =0x0a002000
    ldr w7, [x6,#8]
    cmp w7, #18
    b.ne fail
    adr x6, cell
    ldxr x7, [x6]
    add x7, x7, #1
    stxr w8, x7, [x6]
    cbnz w8, fail
    ldr x9, [x6]
    cmp x9, #1
    b.ne fail
    stxr w8, x7, [x6]
    cbz w8, fail

    // A timer reprogrammed after unmasking must interrupt a busy loop.
    // GICv2, physical EL1 timer on PPI 30.
    mov w19, #'I'
    adr x9, vectors
    msr vbar_el1, x9
    mov x15, #0x08000000
    mov x16, #0x08010000
    mov w7, #1
    str w7, [x15]
    str w7, [x16]
    mov w7, #0x40000000
    str w7, [x15,#0x100]
    mov x17, #0
    msr daifclr, #2
    mov x7, #36
    msr cntp_tval_el0, x7
    mov x7, #1
    msr cntp_ctl_el0, x7
    mov w9, #32
2:
    subs w9, w9, #1
    b.ne 2b
    msr daifset, #2
    cmp x17, #1
    b.ne fail

    // Two 1 GiB blocks. Only the RAM block is accessible from EL0.
    mov w19, #'4'
    adr x9, table
    mov x10, #0x401
    ldr x11, =0x40000441
    stp x10, x11, [x9]
    msr ttbr0_el1, x9
    ldr x10, =0x80190019
    msr tcr_el1, x10
    mrs x11, sctlr_el1
    orr x11, x11, #1
    msr sctlr_el1, x11
    isb
    mov x18, #0
    adr x11, user
    msr elr_el1, x11
    msr spsr_el1, xzr
    eret
user:
    mrs x11, sctlr_el1
    .inst 0x0ee0e000 // PMULL.1Q, not advertised by this CPU
    .inst 0x4e284800 // AESE
    .inst 0x5e000000 // SHA1C
    .inst 0x5e282800 // SHA256SU0
    str wzr, [x20]
    mov x7, #0x80000000
    sub x7, x7, #8
    mov x8, #42
    ldp x7, x8, [x7]
    add x7, x7, #8
    cmp x7, x13
    b.ne fail
    cmp x8, #42
    b.ne fail
    svc #42
    b fail
timer_irq:
    ldr w10, [x16,#12]
    cmp w10, #30
    b.ne fail
    msr cntp_ctl_el0, xzr
    str w10, [x16,#16]
    add x17, x17, #1
    eret
sync:
    mrs x11, esr_el1
    lsr x12, x11, #26
    cmp x18, #5
    b.hs data
    cbnz x12, fail
    b resume
data:
    cmp x18, #6
    b.ne first_fault
    cmp x12, #0x24
    b.ne fail
    mrs x13, far_el1
    mov x14, #0x80000000
    cmp x13, x14
    b.ne fail
    b resume
first_fault:
    cmp x18, #5
    b.ne syscall
    cmp x12, #0x24
    b.ne fail
    mrs x13, far_el1
    cmp x13, x20
    b.ne fail
resume:
    add x18, x18, #1
    mrs x11, elr_el1
    add x11, x11, #4
    msr elr_el1, x11
    eret
syscall:
    cmp x18, #7
    b.ne fail
    cmp x12, #0x15
    b.ne fail
    and x11, x11, #0xffff
    cmp x11, #42
    b.ne fail
    mov w19, #'K'
    mov w1, #'O'
    str w1, [x20]
fail:
    str w19, [x20]
    ldr w0, =0x84000008
    hvc #0
    b fail
    .ltorg
    .balign 8
cell:
    .quad 0
    .balign 2048
vectors:
    .space 640
    b timer_irq
    .space 380
    b sync
    .balign 4096
table:
    .space 4096

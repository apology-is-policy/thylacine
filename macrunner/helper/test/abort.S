// A guest of its own for abort.sh: it makes accesses that a hypervisor cannot carry out from the
// syndrome, and says on the serial port what it was given for each. Loaded flat by QEMU's virt machine
// (-kernel), one CPU, EL1; the serial port's registers are the device the accesses are made at.
    .equ UART, 0x09000000
    .equ REG, UART + 0xfe0          // an identification register, 16-byte aligned: 0x11

    .text
start:
    adr     x0, vectors
    msr     vbar_el1, x0
    adr     x0, stack
    mov     sp, x0
    mov     x0, #(3 << 20)          // SIMD is not trapped
    msr     cpacr_el1, x0
    isb
    ldr     x19, =REG
    mov     x23, #0
    mov     x24, #0

    // Said as "<name> <value>" or "<name> esr=... far=... at=<elr less the instruction's address>".
    .macro  try name, insn:vararg
    adr     x0, 2f
    bl      puts
    adr     x20, 3f                 // where the handler goes on
    adr     x21, 1f                 // the instruction
1:  \insn
    adr     x0, none
    bl      puts
    b       3f
2:  .asciz  "\name"
    .balign 4
3:
    .endm

    // The same from a program: EL0, and back by the exception. One that gets none asks for one.
    .macro  try0 name, insn:vararg
    adr     x0, 2f
    bl      puts
    adr     x20, 3f
    adr     x21, 1f
    msr     spsr_el1, xzr
    msr     elr_el1, x21
    eret
1:  \insn
    svc     #0
2:  .asciz  "\name"
    .balign 4
3:
    .endm

    // Without a word: the undefined ones are counted in x23, and any other answer is said.
    .macro  quiet insn:vararg
    adr     x20, 3f
    adr     x21, 1f
    mov     x24, #1
1:  \insn
3:  mov     x24, #0
    .endm

    // A jump to where no instruction can be had from.
    .macro  try_jump name, to
    adr     x0, 2f
    bl      puts
    adr     x20, 3f
    mov     x21, \to
    br      \to
2:  .asciz  "\name"
    .balign 4
3:
    .endm

    // The control: an access the syndrome describes.
    adr     x0, plain
    bl      puts
    ldr     w0, [x19]
    bl      hex
    bl      newline

    try     "simd-load", ldr q0, [x19]
    try     "simd-store", str q0, [x19]
    try     "pair", ldp x2, x3, [x19]
    try     "exclusive", ldxr w2, [x19]

    try0    "program", ldr q0, [x19]
    try0    "program-pair", ldp x2, x3, [x19]
    try0    "program-exclusive", ldxr w2, [x19]
    try_jump "jump", x19

    // Registers that a hypervisor may be asked for: the interrupt controller's, the timers', the
    // debugger's. Each is served or undefined, and QEMU goes on.
    .irp    reg, s3_0_c4_c6_0, s3_0_c12_c8_4, s3_0_c12_c8_5, s3_0_c12_c8_6, s3_0_c12_c8_7, s3_0_c12_c9_0, s3_0_c12_c9_1, s3_0_c12_c9_2, s3_0_c12_c9_3, s3_0_c12_c11_3, s3_0_c12_c12_2, s3_0_c12_c12_3, s3_0_c12_c12_4, s3_0_c12_c12_5, s3_0_c12_c12_6, s3_0_c12_c12_7, cntpct_el0, cntp_ctl_el0, cntp_cval_el0, cntp_tval_el0, mdccint_el1, cnthctl_el2
    quiet   mrs x2, \reg
    .endr
    mov     x2, #0
    .irp    reg, s3_0_c4_c6_0, s3_0_c12_c8_4, s3_0_c12_c8_5, s3_0_c12_c8_6, s3_0_c12_c8_7, s3_0_c12_c9_0, s3_0_c12_c9_1, s3_0_c12_c9_2, s3_0_c12_c9_3, s3_0_c12_c11_1, s3_0_c12_c11_5, s3_0_c12_c11_6, s3_0_c12_c11_7, s3_0_c12_c12_3, s3_0_c12_c12_4, s3_0_c12_c12_5, s3_0_c12_c12_6, s3_0_c12_c12_7, cntp_ctl_el0, cntp_cval_el0, cntp_tval_el0
    quiet   msr \reg, x2
    .endr
    mov     x2, #-1
    .irp    reg, mdccint_el1, cnthctl_el2, cntp_cval_el0, cntp_ctl_el0
    quiet   msr \reg, x2
    .endr
    adr     x0, registers
    bl      puts
    mov     x0, x23
    bl      hex
    bl      newline
    mov     x2, #3
    msr     cntkctl_el1, x2         // a program may read both counters
    isb
    try0    "program-counter", mrs x2, cntpct_el0

    // A page table that is not in RAM. The first two GiB are mapped as they are, the fifth through a
    // table at the serial port.
    adr     x0, table
    ldr     x1, =0x00000401         // block, access flag, MAIR 0: device
    str     x1, [x0]
    ldr     x1, =0x40000705         // block, access flag, inner shareable, MAIR 1: normal
    str     x1, [x0, #8]
    ldr     x1, =(UART + 3)         // a table
    str     x1, [x0, #32]
    dsb     sy
    ldr     x1, =0xff00
    msr     mair_el1, x1
    ldr     x1, =(25 | (1 << 23) | (3 << 12) | (1 << 10) | (1 << 8) | (1 << 32)) // 39 bits, TTBR0 alone
    msr     tcr_el1, x1
    msr     ttbr0_el1, x0
    isb
    tlbi    vmalle1
    dsb     sy
    isb
    mrs     x1, sctlr_el1
    orr     x1, x1, #1
    msr     sctlr_el1, x1
    isb
    mov     x22, #(4 << 30)
    try     "walk", ldr x2, [x22]
    try     "walk-cache", dc cvac, x22
    try     "walk-translate", at s1e1r, x22
    try_jump "walk-jump", x22
    try     "cache", dc cvac, x19

    adr     x0, end
    bl      puts
    ldr     x0, =0x84000008         // PSCI SYSTEM_OFF
    hvc     #0
    b       .

puts:                               // x0: the text
    ldr     x9, =UART
4:  ldrb    w10, [x0], #1
    cbz     w10, 5f
    str     w10, [x9]
    b       4b
5:  ret

hex:                                // x0: the number, as 16 digits
    ldr     x9, =UART
    mov     x11, #60
6:  lsr     x10, x0, x11
    and     x10, x10, #15
    cmp     x10, #10
    add     x12, x10, #'0'
    add     x10, x10, #('a' - 10)
    csel    x10, x12, x10, lo
    str     w10, [x9]
    subs    x11, x11, #4
    b.ge    6b
    ret

newline:
    ldr     x9, =UART
    mov     w10, #'\n'
    str     w10, [x9]
    ret

given:                              // an exception of the instruction at x21; on to x20 at EL1
    cbz     x24, 7f
    mrs     x0, esr_el1
    lsr     x0, x0, #26
    cbnz    x0, 7f                  // 0: undefined
    add     x23, x23, #1
    b       8f
7:
    adr     x0, esr
    bl      puts
    mrs     x0, esr_el1
    bl      hex
    adr     x0, far
    bl      puts
    mrs     x0, far_el1
    bl      hex
    adr     x0, at
    bl      puts
    mrs     x0, elr_el1
    sub     x0, x0, x21
    bl      hex
    bl      newline
8:  msr     elr_el1, x20
    mov     x0, #0x3c5
    msr     spsr_el1, x0
    eret

plain:   .asciz "plain "
registers: .asciz "registers undefined: "
none:    .asciz " no exception\n"
esr:     .asciz " esr="
far:     .asciz " far="
at:      .asciz " at="
end:     .asciz "end\n"
other:   .asciz " another kind of exception"
    .balign 8
    .ltorg

    .balign 2048
vectors:
    .rept 4
    .balign 128
    b       unexpected
    .endr
    .balign 128
    b       given                   // this EL, synchronous
    .rept 3
    .balign 128
    b       unexpected
    .endr
    .balign 128
    b       given                   // EL0, synchronous
    .rept 7
    .balign 128
    b       unexpected
    .endr
unexpected:
    adr     x0, other
    bl      puts
    b       given

    .balign 4096
table:   .space 4096
    .space  4096
stack:

/* AArch64 counterpart of native_trampoline.S; lifted code needs no more. */
#ifdef __aarch64__
    .text
    /* void wd2_fiber_swap(uint64_t* save_sp, uint64_t load_sp)
     * Frame of 0x100 bytes; host_fibers.c forges one for a fiber's first run. */
    .globl wd2_fiber_swap
    .type wd2_fiber_swap, %function
    .align 4
wd2_fiber_swap:
    sub sp, sp, #0x100
    stp x19, x20, [sp, #0x00]
    stp x21, x22, [sp, #0x10]
    stp x23, x24, [sp, #0x20]
    stp x25, x26, [sp, #0x30]
    stp x27, x28, [sp, #0x40]
    stp x29, x30, [sp, #0x50]
    stp d8,  d9,  [sp, #0x60]
    stp d10, d11, [sp, #0x70]
    stp d12, d13, [sp, #0x80]
    stp d14, d15, [sp, #0x90]
    mrs x2, fpcr
    str x2, [sp, #0xA0]
    mov x3, sp
    str x3, [x0]
    mov sp, x1
    ldp x19, x20, [sp, #0x00]
    ldp x21, x22, [sp, #0x10]
    ldp x23, x24, [sp, #0x20]
    ldp x25, x26, [sp, #0x30]
    ldp x27, x28, [sp, #0x40]
    ldp x29, x30, [sp, #0x50]
    ldp d8,  d9,  [sp, #0x60]
    ldp d10, d11, [sp, #0x70]
    ldp d12, d13, [sp, #0x80]
    ldp d14, d15, [sp, #0x90]
    ldr x2, [sp, #0xA0]
    msr fpcr, x2
    add sp, sp, #0x100
    ret
    .size wd2_fiber_swap, . - wd2_fiber_swap

    /* Only its address is used: lifted_host.c recognises it as an entry point. */
    .globl wd2_native_call4_thunk
    .type wd2_native_call4_thunk, %function
wd2_native_call4_thunk:
    brk #1
    .size wd2_native_call4_thunk, . - wd2_native_call4_thunk
    .section .note.GNU-stack,"",%progbits
#endif

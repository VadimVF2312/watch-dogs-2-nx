/*
 * Native host (x86-64) bridge between SysV-ABI guest code and the host C
 * runtime. Host-only: not part of the Switch/AArch64 build.
 *
 * Every synthetic import stub (16 bytes) loads the symbol index into r10d and
 * jumps to the copy of wd2_native_stub_common placed in the reserved stub
 * page. The common trampoline snapshots guest argument registers and SSE
 * registers into Wd2NativeRegs, calls wd2_native_dispatch() using the host
 * ABI, then restores XMM0-7 (allowing float/double return values to be placed
 * in regs->xmm[0]) and returns to the guest caller.
 *
 * Stack layout of the common trampoline at call time:
 *   [rsp + 0x000 .. 0x01F]  32-byte Windows x64 shadow space for the C call
 *   [rsp + 0x020 .. 0x127]  Wd2NativeRegs frame (0x108 bytes)
 */

    .intel_syntax noprefix

    .equ NR_FRAME,    0x20
    .equ NR_RDI,      0
    .equ NR_RSI,      8
    .equ NR_RDX,      16
    .equ NR_RCX,      24
    .equ NR_R8,       32
    .equ NR_R9,       40
    .equ NR_RAX,      48
    .equ NR_RETADDR,  56
    .equ NR_STACK,    64
    .equ NR_XMM,      128
    .equ NR_SYMIDX,   256
    .equ NR_RBP,      264
    .equ NR_RSP,      272
    .equ NR_TOTAL,    0x138

    .text

    /* void wd2_fiber_swap(uint64_t* save_rsp, uint64_t load_rsp), host ABI.
     * Saves 0x100 bytes below the return address; host_fibers.c forges the
     * same frame for a fiber's first run. */
    .globl wd2_fiber_swap
wd2_fiber_swap:
    sub rsp, 0x100
    movups xmmword ptr [rsp + 0x00], xmm6
    movups xmmword ptr [rsp + 0x10], xmm7
    movups xmmword ptr [rsp + 0x20], xmm8
    movups xmmword ptr [rsp + 0x30], xmm9
    movups xmmword ptr [rsp + 0x40], xmm10
    movups xmmword ptr [rsp + 0x50], xmm11
    movups xmmword ptr [rsp + 0x60], xmm12
    movups xmmword ptr [rsp + 0x70], xmm13
    movups xmmword ptr [rsp + 0x80], xmm14
    movups xmmword ptr [rsp + 0x90], xmm15
    stmxcsr dword ptr [rsp + 0xA0]
    fnstcw word ptr [rsp + 0xA4]
    mov qword ptr [rsp + 0xC0], rbx
    mov qword ptr [rsp + 0xC8], rbp
    mov qword ptr [rsp + 0xD0], rdi
    mov qword ptr [rsp + 0xD8], rsi
    mov qword ptr [rsp + 0xE0], r12
    mov qword ptr [rsp + 0xE8], r13
    mov qword ptr [rsp + 0xF0], r14
    mov qword ptr [rsp + 0xF8], r15
    mov qword ptr [rcx], rsp
    mov rsp, rdx
    movups xmm6, xmmword ptr [rsp + 0x00]
    movups xmm7, xmmword ptr [rsp + 0x10]
    movups xmm8, xmmword ptr [rsp + 0x20]
    movups xmm9, xmmword ptr [rsp + 0x30]
    movups xmm10, xmmword ptr [rsp + 0x40]
    movups xmm11, xmmword ptr [rsp + 0x50]
    movups xmm12, xmmword ptr [rsp + 0x60]
    movups xmm13, xmmword ptr [rsp + 0x70]
    movups xmm14, xmmword ptr [rsp + 0x80]
    movups xmm15, xmmword ptr [rsp + 0x90]
    ldmxcsr dword ptr [rsp + 0xA0]
    fldcw word ptr [rsp + 0xA4]
    mov rbx, qword ptr [rsp + 0xC0]
    mov rbp, qword ptr [rsp + 0xC8]
    mov rdi, qword ptr [rsp + 0xD0]
    mov rsi, qword ptr [rsp + 0xD8]
    mov r12, qword ptr [rsp + 0xE0]
    mov r13, qword ptr [rsp + 0xE8]
    mov r14, qword ptr [rsp + 0xF0]
    mov r15, qword ptr [rsp + 0xF8]
    add rsp, 0x100
    ret

    .globl wd2_native_stub_common
    .globl wd2_native_stub_common_end
wd2_native_stub_common:
    sub rsp, NR_TOTAL
    mov dword ptr [rsp + NR_FRAME + NR_SYMIDX], r10d

    mov qword ptr [rsp + NR_FRAME + NR_RDI], rdi
    mov qword ptr [rsp + NR_FRAME + NR_RSI], rsi
    mov qword ptr [rsp + NR_FRAME + NR_RDX], rdx
    mov qword ptr [rsp + NR_FRAME + NR_RCX], rcx
    mov qword ptr [rsp + NR_FRAME + NR_R8], r8
    mov qword ptr [rsp + NR_FRAME + NR_R9], r9
    mov qword ptr [rsp + NR_FRAME + NR_RAX], rax

    mov qword ptr [rsp + NR_FRAME + NR_RBP], rbp
    lea r10, [rsp + NR_TOTAL]
    mov qword ptr [rsp + NR_FRAME + NR_RSP], r10

    mov r10, qword ptr [rsp + NR_TOTAL]
    mov qword ptr [rsp + NR_FRAME + NR_RETADDR], r10

    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x00], xmm0
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x10], xmm1
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x20], xmm2
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x30], xmm3
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x40], xmm4
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x50], xmm5
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x60], xmm6
    movdqu xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x70], xmm7

    /* Copy 8 stack argument slots (guest [orig_rsp + 8 .. + 72]). */
    lea r10, [rsp + NR_TOTAL + 8]
    lea r11, [rsp + NR_FRAME + NR_STACK]
    movdqu xmm0, xmmword ptr [r10 + 0x00]
    movdqu xmm1, xmmword ptr [r10 + 0x10]
    movdqu xmm2, xmmword ptr [r10 + 0x20]
    movdqu xmm3, xmmword ptr [r10 + 0x30]
    movdqu xmmword ptr [r11 + 0x00], xmm0
    movdqu xmmword ptr [r11 + 0x10], xmm1
    movdqu xmmword ptr [r11 + 0x20], xmm2
    movdqu xmmword ptr [r11 + 0x30], xmm3

    mov ecx, dword ptr [rsp + NR_FRAME + NR_SYMIDX]
    lea rdx, [rsp + NR_FRAME]
    movabs r11, OFFSET FLAT:wd2_native_dispatch
    call r11

    movdqu xmm0, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x00]
    movdqu xmm1, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x10]
    movdqu xmm2, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x20]
    movdqu xmm3, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x30]
    movdqu xmm4, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x40]
    movdqu xmm5, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x50]
    movdqu xmm6, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x60]
    movdqu xmm7, xmmword ptr [rsp + NR_FRAME + NR_XMM + 0x70]

    mov rdi, qword ptr [rsp + NR_FRAME + NR_RDI]
    mov rsi, qword ptr [rsp + NR_FRAME + NR_RSI]
    mov rdx, qword ptr [rsp + NR_FRAME + NR_RDX]
    mov rcx, qword ptr [rsp + NR_FRAME + NR_RCX]
    mov r8,  qword ptr [rsp + NR_FRAME + NR_R8]
    mov r9,  qword ptr [rsp + NR_FRAME + NR_R9]

    add rsp, NR_TOTAL
    ret
wd2_native_stub_common_end:

/*
 * Guest setjmp/longjmp (SysV ABI, FreeBSD amd64 jmp_buf: 12 qwords).
 * rip, rbx, rsp, rbp, r12-r15, then x87 control word and MXCSR.
 */
    .globl wd2_native_guest_setjmp
wd2_native_guest_setjmp:
    mov rdx, qword ptr [rsp]
    mov qword ptr [rdi + 0x00], rdx
    mov qword ptr [rdi + 0x08], rbx
    mov qword ptr [rdi + 0x10], rsp
    mov qword ptr [rdi + 0x18], rbp
    mov qword ptr [rdi + 0x20], r12
    mov qword ptr [rdi + 0x28], r13
    mov qword ptr [rdi + 0x30], r14
    mov qword ptr [rdi + 0x38], r15
    fnstcw word ptr [rdi + 0x40]
    stmxcsr dword ptr [rdi + 0x44]
    xor eax, eax
    ret

    .globl wd2_native_guest_longjmp
wd2_native_guest_longjmp:
    mov eax, esi
    test eax, eax
    jne 1f
    inc eax
1:
    fldcw word ptr [rdi + 0x40]
    ldmxcsr dword ptr [rdi + 0x44]
    mov rbx, qword ptr [rdi + 0x08]
    mov rsp, qword ptr [rdi + 0x10]
    mov rbp, qword ptr [rdi + 0x18]
    mov r12, qword ptr [rdi + 0x20]
    mov r13, qword ptr [rdi + 0x28]
    mov r14, qword ptr [rdi + 0x30]
    mov r15, qword ptr [rdi + 0x38]
    mov rdx, qword ptr [rdi + 0x00]
    mov qword ptr [rsp], rdx
    ret

/*
 * int64_t wd2_native_call_entry(uint64_t entry, uint64_t arg0,
 *                               uint64_t arg1, uint64_t guest_stack_top)
 * Host ABI: rcx, rdx, r8, r9. Switches to the guest stack and calls entry
 * using the SysV ABI (rdi=arg0, rsi=arg1), then restores host callee-saved
 * registers and returns the guest RAX.
 */
    /*
 * Guest-side shim for wd2_native_call_entry: rdi points at
 * { fn, a0, a1, a2, a3 }; tail-calls fn with the four SysV arguments.
 */
.globl wd2_native_call4_thunk
wd2_native_call4_thunk:
    mov rax, [rdi]
    mov rsi, [rdi + 16]
    mov rdx, [rdi + 24]
    mov rcx, [rdi + 32]
    mov rdi, [rdi + 8]
    jmp rax

.globl wd2_native_call_entry
wd2_native_call_entry:
    push rbp
    mov rbp, rsp
    push rbx
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 0x120
    movdqu xmmword ptr [rsp + 0x00], xmm6
    movdqu xmmword ptr [rsp + 0x10], xmm7
    movdqu xmmword ptr [rsp + 0x20], xmm8
    movdqu xmmword ptr [rsp + 0x30], xmm9
    movdqu xmmword ptr [rsp + 0x40], xmm10
    movdqu xmmword ptr [rsp + 0x50], xmm11
    movdqu xmmword ptr [rsp + 0x60], xmm12
    movdqu xmmword ptr [rsp + 0x70], xmm13
    movdqu xmmword ptr [rsp + 0x80], xmm14
    movdqu xmmword ptr [rsp + 0x90], xmm15

    mov r10, rcx
    mov rdi, rdx
    mov rsi, r8
    mov rsp, r9
    call r10

    lea rsp, [rbp - 0x158]
    movdqu xmm6, xmmword ptr [rsp + 0x00]
    movdqu xmm7, xmmword ptr [rsp + 0x10]
    movdqu xmm8, xmmword ptr [rsp + 0x20]
    movdqu xmm9, xmmword ptr [rsp + 0x30]
    movdqu xmm10, xmmword ptr [rsp + 0x40]
    movdqu xmm11, xmmword ptr [rsp + 0x50]
    movdqu xmm12, xmmword ptr [rsp + 0x60]
    movdqu xmm13, xmmword ptr [rsp + 0x70]
    movdqu xmm14, xmmword ptr [rsp + 0x80]
    movdqu xmm15, xmmword ptr [rsp + 0x90]

    lea rsp, [rbp - 0x38]
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbx
    pop rbp
    ret

/*
 * Vectored exception handler entry.
 *
 * The CPU exception may have happened on the guest stack with the guest FS
 * base active. Do not run any C code there: switch to a dedicated host stack,
 * restore the host FS base (exported by host_runner_main.c) and call the C
 * reporting routine, which never returns.
 *
 * Host ABI: rcx = PEXCEPTION_POINTERS.
 */
    .globl wd2_host_veh_entry
wd2_host_veh_entry:
    /*
     * Serialize exceptions from multiple guest threads: the VEH uses one
     * dedicated stack and shared save slots. The lock is released only on
     * EXCEPTION_CONTINUE_EXECUTION; fatal reports terminate the process.
     */
    lea r11, [rip + wd2_host_veh_lock]
1:
    xor eax, eax
    mov edx, 1
    lock cmpxchg dword ptr [r11], edx
    je 3f
    pause
    jmp 1b
3:
    /*
     * Save the interrupted context's RSP and FS base. Note that Windows may
     * already have restored FS from the KTHREAD on exception dispatch, so
     * wd2_host_veh_fault_fs is the base the VEH itself observes (0 if the
     * kernel reloaded it). The filter uses it for diagnostics and can resume
     * guest execution after restoring the guest TLS base.
     */
    movabs r11, OFFSET FLAT:wd2_host_veh_saved_rsp
    mov qword ptr [r11], rsp
    rdfsbase r10
    movabs r11, OFFSET FLAT:wd2_host_veh_fault_fs
    mov qword ptr [r11], r10
    lea rsp, [rip + wd2_host_veh_stack_top]
    and rsp, -16
    sub rsp, 0x20
    mov r10, qword ptr [rip + wd2_host_fs_base]
    wrfsbase r10
    movabs r11, OFFSET FLAT:wd2_host_veh_filter
    call r11
    cmp eax, -1
    jne 2f
    movabs r11, OFFSET FLAT:wd2_host_veh_saved_rsp
    mov rsp, qword ptr [r11]
    lea r11, [rip + wd2_host_veh_lock]
    mov dword ptr [r11], 0
    ret
2:
    ud2
    jmp 2b

    .data
    .balign 4
wd2_host_veh_lock:
    .long 0
    .balign 8
    .globl wd2_host_veh_saved_rsp
wd2_host_veh_saved_rsp:
    .quad 0
    .globl wd2_host_veh_fault_fs
wd2_host_veh_fault_fs:
    .quad 0

    .section .bss
    .balign 16
wd2_host_veh_stack:
    .space 0x10000
    .globl wd2_host_veh_stack_top
wd2_host_veh_stack_top:

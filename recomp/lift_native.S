/*
 * int wd2_native_run(void): runs the original function at wd2_native_target
 * with every register loaded from wd2_native_state, then stores them all back.
 * Returns 0, or 1 when the exception handler redirected to
 * wd2_native_recover. Host ABI: Windows x64.
 */
    .intel_syntax noprefix
    .text
    .globl wd2_native_run
    .globl wd2_native_recover
wd2_native_run:
    push rbp
    push rbx
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 0xA8
    .irp i, 6,7,8,9,10,11,12,13,14,15
    movups [rsp + (\i - 6) * 16], xmm\i
    .endr
    mov [rip + wd2_native_host_rsp], rsp
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    vmovups ymm\i, [rip + wd2_native_state + 128 + \i * 32]
    .endr
    mov rax, [rip + wd2_native_state + 0]
    mov rcx, [rip + wd2_native_state + 8]
    mov rdx, [rip + wd2_native_state + 16]
    mov rbx, [rip + wd2_native_state + 24]
    mov rbp, [rip + wd2_native_state + 40]
    mov rsi, [rip + wd2_native_state + 48]
    mov rdi, [rip + wd2_native_state + 56]
    mov r8,  [rip + wd2_native_state + 64]
    mov r9,  [rip + wd2_native_state + 72]
    mov r10, [rip + wd2_native_state + 80]
    mov r11, [rip + wd2_native_state + 88]
    mov r12, [rip + wd2_native_state + 96]
    mov r13, [rip + wd2_native_state + 104]
    mov r14, [rip + wd2_native_state + 112]
    mov r15, [rip + wd2_native_state + 120]
    mov rsp, [rip + wd2_native_state + 32]
    add rsp, 8                  /* the call pushes its return address here */
    call [rip + wd2_native_target]
    mov [rip + wd2_native_state + 0], rax
    mov [rip + wd2_native_state + 8], rcx
    mov [rip + wd2_native_state + 16], rdx
    mov [rip + wd2_native_state + 24], rbx
    mov [rip + wd2_native_state + 32], rsp
    mov [rip + wd2_native_state + 40], rbp
    mov [rip + wd2_native_state + 48], rsi
    mov [rip + wd2_native_state + 56], rdi
    mov [rip + wd2_native_state + 64], r8
    mov [rip + wd2_native_state + 72], r9
    mov [rip + wd2_native_state + 80], r10
    mov [rip + wd2_native_state + 88], r11
    mov [rip + wd2_native_state + 96], r12
    mov [rip + wd2_native_state + 104], r13
    mov [rip + wd2_native_state + 112], r14
    mov [rip + wd2_native_state + 120], r15
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    vmovups [rip + wd2_native_state + 128 + \i * 32], ymm\i
    .endr
    xor eax, eax
    jmp 1f
wd2_native_recover:
    mov eax, 1
1:
    cld
    mov rsp, [rip + wd2_native_host_rsp]
    vzeroupper
    .irp i, 6,7,8,9,10,11,12,13,14,15
    movups xmm\i, [rsp + (\i - 6) * 16]
    .endr
    add rsp, 0xA8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbx
    pop rbp
    ret

    .data
    .balign 32
    .globl wd2_native_state
wd2_native_state:
    .space 1024
    .globl wd2_native_target
wd2_native_target:
    .quad 0
    .globl wd2_native_host_rsp
wd2_native_host_rsp:
    .quad 0

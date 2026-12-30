/*
 * void wd2_call_original(Wd2Cpu* c, uint64_t fn), Windows x64 host ABI.
 * Calls original guest code on the guest stack with the state in *c. The
 * return address already on the guest stack is replaced by ours; rbx, which
 * the callee preserves, keeps c.
 */
    .intel_syntax noprefix
    .text
    .globl wd2_call_original
wd2_call_original:
    push rbp
    push rbx
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 0xB8
    .irp i, 6,7,8,9,10,11,12,13,14,15
    movups [rsp + (\i - 6) * 16], xmm\i
    .endr
    mov rbx, rcx
    mov rax, [rbx + 32]             /* guest rsp */
    mov r11, rdx
    mov r10, rsp
    /* Host rsp goes where the guest cannot reach it: Wd2Cpu.host_rsp. */
    mov [rbx + 656], r10
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    vmovups ymm\i, [rbx + 128 + \i * 32]
    .endr
    mov rcx, [rbx + 8]
    mov rdx, [rbx + 16]
    mov rbp, [rbx + 40]
    mov rsi, [rbx + 48]
    mov rdi, [rbx + 56]
    mov r8,  [rbx + 64]
    mov r9,  [rbx + 72]
    mov r10, [rbx + 80]
    mov r12, [rbx + 96]
    mov r13, [rbx + 104]
    mov r14, [rbx + 112]
    mov r15, [rbx + 120]
    lea rsp, [rax + 8]
    mov rax, [rbx + 0]
    call r11
    mov [rbx + 0], rax
    mov [rbx + 8], rcx
    mov [rbx + 16], rdx
    mov [rbx + 32], rsp
    mov [rbx + 40], rbp
    mov [rbx + 48], rsi
    mov [rbx + 56], rdi
    mov [rbx + 64], r8
    mov [rbx + 72], r9
    mov [rbx + 80], r10
    mov [rbx + 88], r11
    mov [rbx + 96], r12
    mov [rbx + 104], r13
    mov [rbx + 112], r14
    mov [rbx + 120], r15
    .irp i, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    vmovups [rbx + 128 + \i * 32], ymm\i
    .endr
    mov rsp, [rbx + 656]
    vzeroupper
    .irp i, 6,7,8,9,10,11,12,13,14,15
    movups xmm\i, [rsp + (\i - 6) * 16]
    .endr
    add rsp, 0xB8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbx
    pop rbp
    ret

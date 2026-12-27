/* Standalone Linux x86-64 ELF. No loader, libc, environment reads or I/O.
 * argv[1] is an ordered list of page numbers. argv[2] is the expected
 * 32-bit result. Both encode nibbles with A..P to avoid NUL bytes. */
.text
.global _start
_start:
    mov (%rsp), %r12
    cmp $3, %r12
    jb .bad
    mov 16(%rsp), %rbx
    mov 24(%rsp), %rsi
    mov $8, %ecx
    xor %ebp, %ebp
.decode:
    lodsb
    sub $65, %al
    cmp $15, %al
    ja .bad
    shl $4, %ebp
    or %al, %bpl
    loop .decode
    cmpb $0, (%rsi)
    jne .bad
    /* Warm the stack slot used by each call before the first stop. */
    push %rbp
    pop %rbp
    cmp $4, %r12
    jne .begin
    call .stop
.begin:
    mov $1, %edi
.next:
    movzbl (%rbx), %eax
    test %eax, %eax
    jz .done
    sub $65, %eax
    cmp $15, %eax
    ja .bad
    movzbl 1(%rbx), %ecx
    sub $65, %ecx
    cmp $15, %ecx
    ja .bad
    shl $4, %eax
    or %ecx, %eax
    shl $12, %eax
    add $routines, %eax
    call *%rax
    mov %eax, %edi
    add $2, %rbx
    jmp .next
.done:
    cmp %ebp, %edi
    jne .bad
    cmp $4, %r12
    jne .success
    call .stop
.success:
    xor %edi, %edi
    jmp .exit
.bad:
    mov $1, %edi
.exit:
    mov $60, %eax
    syscall
.stop:
    mov $39, %eax                 /* getpid */
    syscall
    mov %eax, %edi
    mov $19, %esi                 /* SIGSTOP, diagnostic children only */
    mov $62, %eax                 /* kill */
    syscall
    test %rax, %rax
    jne .bad
    ret

.section .routines,"ax",@progbits
.balign 4096
routines:
.set ordinal, 1
.rept 256
    imul $33, %edi, %eax
    add $ordinal, %eax
    ret
    .balign 4096, 0x90
    .set ordinal, ordinal+1
.endr
.section .note.GNU-stack,"",@progbits

#if defined(__APPLE__)
.macro begin_function name
.globl _\name
.private_extern _\name
_\name:
.endm
.macro end_function name
.endm
#else
#include <cet.h>
.section .note.GNU-stack, "", @progbits
.macro begin_function name
.globl \name
.hidden \name
.type \name, @function
\name:
_CET_ENDBR
.endm
.macro end_function name
.size \name, .-\name
.endm
#endif

.text
begin_function swap_stacks
	push %rbp
	push %rbx
	push %r12
	push %r13
	push %r14
	push %r15
	mov %rsp, (%rdi)
	mov (%rsi), %rsp
	pop %r15
	pop %r14
	pop %r13
	pop %r12
	pop %rbx
	pop %rbp
	ret
end_function swap_stacks

begin_function prepare_entry
	sub $64, %rdi
	xor %eax, %eax
	mov %rax, (%rdi)
	mov %rax, 8(%rdi)
	mov %rax, 16(%rdi)
	mov %rax, 24(%rdi)
	mov %rax, 32(%rdi)
	mov %rax, 40(%rdi)
	mov %rsi, 48(%rdi)
	mov %rax, 56(%rdi)
	mov %rdi, %rax
	ret
end_function prepare_entry

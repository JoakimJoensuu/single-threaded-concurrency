#if defined(__APPLE__)
.macro begin_function name
.globl _\name
.private_extern _\name
_\name:
.endm
.macro end_function name
.endm
#else
.section .note.GNU-stack, "", %progbits
.macro begin_function name
.globl \name
.hidden \name
.type \name, %function
\name:
bti c
.endm
.macro end_function name
.size \name, .-\name
.endm
#endif

.text
begin_function swap_stacks
	stp x29, x30, [sp, #-16]!
	stp x27, x28, [sp, #-16]!
	stp x25, x26, [sp, #-16]!
	stp x23, x24, [sp, #-16]!
	stp x21, x22, [sp, #-16]!
	stp x19, x20, [sp, #-16]!
	stp d14, d15, [sp, #-16]!
	stp d12, d13, [sp, #-16]!
	stp d10, d11, [sp, #-16]!
	stp d8, d9, [sp, #-16]!
	mov x2, sp
	str x2, [x0]
	ldr x2, [x1]
	mov sp, x2
	ldp d8, d9, [sp], #16
	ldp d10, d11, [sp], #16
	ldp d12, d13, [sp], #16
	ldp d14, d15, [sp], #16
	ldp x19, x20, [sp], #16
	ldp x21, x22, [sp], #16
	ldp x23, x24, [sp], #16
	ldp x25, x26, [sp], #16
	ldp x27, x28, [sp], #16
	ldp x29, x30, [sp], #16
	ret
end_function swap_stacks

begin_function prepare_entry
	sub x0, x0, #160
	stp xzr, xzr, [x0, #0]
	stp xzr, xzr, [x0, #16]
	stp xzr, xzr, [x0, #32]
	stp xzr, xzr, [x0, #48]
	stp xzr, xzr, [x0, #64]
	stp xzr, xzr, [x0, #80]
	stp xzr, xzr, [x0, #96]
	stp xzr, xzr, [x0, #112]
	stp xzr, xzr, [x0, #128]
	stp xzr, x1, [x0, #144]
	ret
end_function prepare_entry

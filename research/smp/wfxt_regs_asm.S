/*
 * wait_regs(uint64_t out[29], uint64_t deadline, int wfe): fill x0-x16 and
 * x19-x28 with 0x1000 + n, wait (WFET until deadline, or WFE), store them
 * to out[n]. Saves and restores the callee-saved registers.
 */
	.text
	.globl	wait_regs
	.type	wait_regs, %function
wait_regs:
	stp	x29, x30, [sp, #-112]!
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	str	x0, [sp, #96]		/* out: sp survives the wait, x29 may not */
	mov	x30, x2			/* wfe? */
	mov	x17, x1			/* deadline */
	mov	x0, #0x1000
	mov	x1, #0x1001
	mov	x2, #0x1002
	mov	x3, #0x1003
	mov	x4, #0x1004
	mov	x5, #0x1005
	mov	x6, #0x1006
	mov	x7, #0x1007
	mov	x8, #0x1008
	mov	x9, #0x1009
	mov	x10, #0x100a
	mov	x11, #0x100b
	mov	x12, #0x100c
	mov	x13, #0x100d
	mov	x14, #0x100e
	mov	x15, #0x100f
	mov	x16, #0x1010
	mov	x19, #0x1013
	mov	x20, #0x1014
	mov	x21, #0x1015
	mov	x22, #0x1016
	mov	x23, #0x1017
	mov	x24, #0x1018
	mov	x25, #0x1019
	mov	x26, #0x101a
	mov	x27, #0x101b
	mov	x28, #0x101c
	cbnz	x30, 1f
	.inst	0xd5031011		/* wfet x17 */
	b	2f
1:	sevl
	wfe
	wfe
2:	ldr	x29, [sp, #96]		/* out */
	stp	x0, x1, [x29, #0]
	stp	x2, x3, [x29, #16]
	stp	x4, x5, [x29, #32]
	stp	x6, x7, [x29, #48]
	stp	x8, x9, [x29, #64]
	stp	x10, x11, [x29, #80]
	stp	x12, x13, [x29, #96]
	stp	x14, x15, [x29, #112]
	str	x16, [x29, #128]
	stp	x19, x20, [x29, #152]
	stp	x21, x22, [x29, #168]
	stp	x23, x24, [x29, #184]
	stp	x25, x26, [x29, #200]
	stp	x27, x28, [x29, #216]
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	ldp	x29, x30, [sp], #112
	ret
	.size	wait_regs, . - wait_regs
	.section .note.GNU-stack,"",%progbits

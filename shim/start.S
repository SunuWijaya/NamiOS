/*
 * Generic ARM64 NamiOS boot shim entry: arm64 Linux Image header so Android
 * bootloaders (ABL, U-Boot, Samsung S-Boot, MediaTek LK) treat us like a
 * Linux kernel. Supports both EL1 and EL2 entry, MMU/D-cache off, x0 = DTB.
 */
	.section .text.head, "ax"
	.globl _head
_head:
	b	_start			/* code0 */
	.long	0			/* code1 */
	.quad	0x80000			/* text_offset: ABL/Linux standard 0x80000 */
	.quad	_end			/* image_size (linked at 0) */
	.quad	0xa			/* flags: LE, 4K pages, place anywhere */
	.quad	0			/* res2 */
	.quad	0			/* res3 */
	.quad	0			/* res4 */
	.ascii	"ARM\x64"		/* magic */
	.long	0			/* res5 (PE offset) */

/*
 * Drop cleanly from EL2 to EL1h when the bootloader enters at EL2 (e.g. Pixel
 * Tensor, Exynos, MediaTek, or QEMU virtualization=on). Matches XNU start.s:
 * HCR_EL2.RW=1, CNTHCTL_EL2=3, CNTVOFF_EL2=0, ICC_SRE_EL2 (when GICv3+ present),
 * CPTR_EL2=0, clean ARMv8/v9 SCTLR_EL1 (MMU/C/I/BTI/MTE off), CPACR_EL1 FPEN=3
 * (SVE disabled), and eret to EL1h. Preserves x0 and x19; clobbers x1.
 */
.macro drop_el2_to_el1 el1_label
	mrs	x1, CurrentEL
	cmp	x1, #0x8
	b.ne	\el1_label
	mov	x1, #(1 << 31)		/* HCR_EL2.RW = 1 (AArch64 EL1), no stage-2 */
	msr	hcr_el2, x1
	msr	vttbr_el2, xzr
	msr	cptr_el2, xzr		/* no FP/SIMD/trace traps; SVE trapped until enabled */
	msr	mdcr_el2, xzr
	mov	x1, #3			/* EL1PCTEN | EL1PCEN */
	msr	cnthctl_el2, x1
	msr	cntvoff_el2, xzr
	/* Enable GICv3/v4 system-register access at EL1 if GIC CPU interface exists. */
	mrs	x1, id_aa64pfr0_el1
	ubfx	x1, x1, #24, #4		/* GIC field [27:24] */
	cbz	x1, 90f
	mrs	x1, s3_4_c12_c9_5	/* ICC_SRE_EL2 */
	orr	x1, x1, #1		/* SRE (bit 0) */
	orr	x1, x1, #8		/* Enable (bit 3) */
	msr	s3_4_c12_c9_5, x1
	isb
90:
	/* Known ARMv8/v9 SCTLR_EL1 RES1 bits (0x30d00800), M/C/I/BTI/MTE off. */
	movz	x1, #0x0800
	movk	x1, #0x30d0, lsl #16
	msr	sctlr_el1, x1
	mov	x1, #(3 << 20)		/* CPACR_EL1.FPEN=0b11, ZEN=0b00 (SVE off) */
	msr	cpacr_el1, x1
	isb
	adrp	x1, \el1_label
	add	x1, x1, :lo12:\el1_label
	msr	elr_el2, x1
	mov	x1, #0x3c5		/* DAIF masked, AArch64 EL1h */
	msr	spsr_el2, x1
	eret
\el1_label:
.endm

	.text
	.globl _start
_start:
	msr	daifset, #0xf
	mov	x19, x0			/* DTB pointer from bootloader */
	drop_el2_to_el1 _start_el1
	msr	spsel, #1
	adrp	x1, _stack_top
	add	x1, x1, :lo12:_stack_top
	mov	sp, x1
	adrp	x1, vectors
	add	x1, x1, :lo12:vectors
	msr	vbar_el1, x1
	isb
	/* Instruction cache on (it works with the MMU off): or every loop is fetched from DRAM. */
	ic	iallu
	dsb	sy
	isb
	mrs	x20, sctlr_el1		/* as bootloader/EL2-drop left it, for XNU */
	orr	x1, x20, #(1 << 12)
	msr	sctlr_el1, x1
	isb
	/* zero .bss */
	adrp	x1, _bss_start
	add	x1, x1, :lo12:_bss_start
	adrp	x2, _bss_end
	add	x2, x2, :lo12:_bss_end
1:	cmp	x1, x2
	b.hs	2f
	str	xzr, [x1], #8
	b	1b
2:	adrp	x1, sctlr_enter
	str	x20, [x1, :lo12:sctlr_enter]
	mov	x0, x19
	bl	shim_main
3:	wfe
	b	3b

/* PSCI CPU_ON target. x0 = context id = cpu index (1..15). */
	.globl secondary_entry
secondary_entry:
	msr	daifset, #0xf
	drop_el2_to_el1 _secondary_el1
	msr	spsel, #1
	adrp	x1, _sec_stacks
	add	x1, x1, :lo12:_sec_stacks
	add	x1, x1, x0, lsl #12
	add	x1, x1, #0x1000
	mov	sp, x1
	adrp	x1, vectors
	add	x1, x1, :lo12:vectors
	msr	vbar_el1, x1
	isb
	bl	secondary_main
4:	wfe
	b	4b

/*
 * Exception vectors. Each slot stashes x29/x30, loads its slot number
 * and jumps to the common path, which saves x0-x28 and calls
 * exc_handler(slot, regs). IRQs return; everything else ends in the
 * on-screen panic.
 */
.macro vent slot
	.balign	0x80
	stp	x29, x30, [sp, #-16]!
	mov	x29, #\slot
	b	exc_common
.endm

	.balign	0x800
	.globl vectors
vectors:
	vent 0
	vent 1
	vent 2
	vent 3
	vent 4
	vent 5
	vent 6
	vent 7
	vent 8
	vent 9
	vent 10
	vent 11
	vent 12
	vent 13
	vent 14
	vent 15

exc_common:
	sub	sp, sp, #(30 * 8)
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	str	x28, [sp, #224]
	mov	x0, x29
	mov	x1, sp
	bl	exc_handler
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldr	x28, [sp, #224]
	add	sp, sp, #(30 * 8)
	ldp	x29, x30, [sp], #16
	eret

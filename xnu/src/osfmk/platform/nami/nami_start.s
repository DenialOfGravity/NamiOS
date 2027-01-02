/*
 * NamiOS early-boot and PSCI secondary CPU startup helpers.
 *
 * Separated from osfmk/arm64/start.s into a NamiOS-owned assembly file so
 * Apple's start.s stays minimal and within per-file rebase headroom.
 *
 * All routines here run with the MMU and caches OFF (physical addressing, no
 * stack) using PC-relative branches/addressing and explicit register contracts.
 */
#include "assym.s"
#include <arm64/asm.h>
#include <arm64/proc_reg.h>
#include <arm64/machine_machdep.h>
#include <pexpert/arm64/board_config.h>
#include <machine/asm.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

	.text

/*
 * PSCI CPU_ON / CPU_SUSPEND physical entry: x0=context_id, no stack, MMU/caches off.
 * Keep this separate from __start (which requires x0=boot_args PA).
 * Firmware may return at EL1 or EL2; check before accessing EL1 state.
 * The EL2 path assumes no resident hypervisor and CNTVOFF_EL2=0 on boot.
 */
	.align 2
	.globl EXT(sweet_secondary_entry)
LEXT(sweet_secondary_entry)
	msr		DAIFSet, #0xf
	mrs		x1, CurrentEL
	cmp		x1, #0x4
	b.eq	Lsweet_secondary_el1
	cmp		x1, #0x8
	b.ne	Lsweet_secondary_bad_el
	adrp	x1, EXT(LowExceptionVectorBase)@page
	add		x1, x1, EXT(LowExceptionVectorBase)@pageoff
	msr		VBAR_EL2, x1
	/*
	 * No stage 2, AArch64 EL1, no EL2 traps on ARMv8.3+ PAC/MTE/SCXT:
	 * HCR_EL2 = RW(31) | APK(40) | API(41) | EnSCXT(53) | ATA(56).
	 * ISB immediately so CPTR_EL2/CNTHCTL_EL2 use non-VHE layout if E2H was 1.
	 */
	MOV64	x1, 0x0120030080000000
	msr		HCR_EL2, x1
	isb
	msr		VTTBR_EL2, xzr
	msr		CPTR_EL2, xzr
	msr		MDCR_EL2, xzr
	mov		x1, #3
	msr		CNTHCTL_EL2, x1
	msr		CNTVOFF_EL2, xzr
	/* Permit ICC_SRE_EL1 and GICv3/v4 system-register access when GIC CPU interface exists. */
	mrs		x1, ID_AA64PFR0_EL1
	ubfx	x1, x1, #24, #4
	cbz		x1, Lsweet_secondary_nogic
	mrs		x1, ICC_SRE_EL2
	orr		x1, x1, #1
	orr		x1, x1, #8
	msr		ICC_SRE_EL2, x1
	isb
Lsweet_secondary_nogic:
	/* Known Armv8/v9 SCTLR RES1 bits, M/C/I/BTI/MTE/EnIA..DB off, little endian; FP on, SVE/SME off. */
	MOV64	x1, 0x30d00800
	msr		SCTLR_EL1, x1
	/* Zero APGAKey when HW generic PAC (GPA/GPI/GPA3) is advertised so PACGA is deterministic. */
	mrs		x1, ID_AA64ISAR1_EL1
	tst		x1, #(0xff << 24)
	b.ne	Lsweet_secondary_zero_apga
	mrs		x1, S3_0_C0_C6_2
	tst		x1, #(0xf << 8)
	b.eq	Lsweet_secondary_no_apga
Lsweet_secondary_zero_apga:
	msr		S3_0_C2_C3_0, xzr
	msr		S3_0_C2_C3_1, xzr
Lsweet_secondary_no_apga:
	mov		x1, #(3 << 20)
	msr		CPACR_EL1, x1
	isb
	adrp	x1, Lsweet_secondary_el1@page
	add		x1, x1, Lsweet_secondary_el1@pageoff
	msr		ELR_EL2, x1
	mov		x1, #0x3c5			// DAIF masked, AArch64 EL1h
	msr		SPSR_EL2, x1
	eret
Lsweet_secondary_bad_el:
	b		.
Lsweet_secondary_el1:
	/* x0 is deliberately unused; reset_vector selects CPU data by MPIDR. */
	msr		SPSel, #1
	b		EXT(LowResetVectorBase)

/*
 * Cold-boot CPACR_EL1 sanitization and Stage 0 early framebuffer marker.
 * Called from start_first_cpu before VBAR/stack/page tables exist.
 *   In:       x20 = PA of boot_args
 *   Clobbers: x0-x5, flags (preserves x19-x29, sp)
 */
	.align 2
	.globl EXT(nami_start_early_mark)
LEXT(nami_start_early_mark)
	/* Sanitize ARMv9 CPACR_EL1 (FPEN=3, ZEN=0 SVE off, SMEN=0 SME off) on cold boot. */
	mov		x0, #(3 << 20)
	msr		CPACR_EL1, x0
	isb
	/* Stage 0: white 64x32 band from boot_args.Video, no stack or page tables needed.
	 * Skipped in quiet boot (kBootFlagsSweetQuiet) or when no framebuffer is passed. */
	ldr		x0, [x20, BA_BOOT_FLAGS]
	tbnz	x0, #40, Lnami_mark_done
	ldr		x0, [x20, BA_VIDEO_BASE]
	cbz		x0, Lnami_mark_done
	ldr		x4, [x20, BA_VIDEO_ROWBYTES]
	cmp		x4, #(64 * 4)
	b.lo	Lnami_mark_done
	ldr		x2, [x20, BA_VIDEO_HEIGHT]
	cmp		x2, #32
	b.lo	Lnami_mark_done
	sub		x2, x2, #32
	madd	x0, x2, x4, x0
	mov		w1, #-1
	mov		x2, #32
Lnami_mark_row:
	mov		x3, #64
	mov		x5, x0
Lnami_mark_pixel:
	str		w1, [x5], #4
	subs	x3, x3, #1
	b.ne	Lnami_mark_pixel
	add		x0, x0, x4
	subs	x2, x2, #1
	b.ne	Lnami_mark_row
	dsb		sy
Lnami_mark_done:
	ret

/*
 * Splash framebuffer bootstrap mapping: map all 32MB Device-GRE L2 blocks
 * covering [v_baseAddr, v_baseAddr + v_rowBytes * v_height) in the EXISTING
 * V=P L2 table ONLY when both phys_base (x23) and the framebuffer live in
 * L1 slot 0 (< 64 GiB). High-PA kernels (>= 64 GiB) defer early_fb until
 * sweet_early_relocate() so bootstrap L2 entries are never corrupted.
 *   In:       x20 = PA of boot_args
 *             x23 = kernel physical base
 *             x25 = PA of bootstrap_pagetables
 *   Clobbers: x6, x9-x14, flags (preserves x19-x29, sp)
 */
	.align 2
	.globl EXT(nami_start_map_fb)
LEXT(nami_start_map_fb)
	lsr		x6, x23, #(ARM_TT_L1_SHIFT)
	cbnz	x6, Lnami_fb_map_done
	ldr		x10, [x20, BA_VIDEO_BASE]
	cbz		x10, Lnami_fb_map_done
	ldr		x11, [x20, BA_VIDEO_ROWBYTES]
	cbz		x11, Lnami_fb_map_done
	ldr		x12, [x20, BA_VIDEO_HEIGHT]
	cbz		x12, Lnami_fb_map_done
	mul		x11, x11, x12
	cbz		x11, Lnami_fb_map_done
	add		x12, x10, x11
	sub		x12, x12, #1
	cmp		x12, x10
	b.lo	Lnami_fb_map_done
	and		x10, x10, #~(ARM_TT_L2_SIZE - 1)
	and		x12, x12, #~(ARM_TT_L2_SIZE - 1)
	lsr		x6, x12, #(ARM_TT_L1_SHIFT)
	cbnz	x6, Lnami_fb_map_done
	MOV64	x11, (ARM_TTE_TYPE_BLOCK | ARM_TTE_VALID | ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) | ARM_TTE_BLOCK_ATTRINDX(CACHE_ATTRINDX_POSTED_COMBINED_REORDERED) | ARM_TTE_BLOCK_AF | ARM_TTE_BLOCK_PNX | ARM_TTE_BLOCK_NX)
	MOV64	x14, ARM_TT_L2_SIZE
	add		x13, x25, #(2 * PGBYTES)
Lnami_fb_map_loop:
	orr		x6, x11, x10
	and		x9, x10, #(ARM_TT_L2_INDEX_MASK)
	lsr		x9, x9, #(ARM_TT_L2_SHIFT)
	str		x6, [x13, x9, lsl #TTE_SHIFT]
	cmp		x10, x12
	b.hs	Lnami_fb_map_done
	add		x10, x10, x14
	b		Lnami_fb_map_loop
Lnami_fb_map_done:
	ret

#endif /* ARM64_BOARD_CONFIG_NAMI */

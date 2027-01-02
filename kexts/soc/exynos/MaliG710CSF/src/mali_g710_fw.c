/*
 * mali_g710_fw.c — Deferred CSF firmware loader, MCU boot, GLB handshake, and
 * CSG slot 0 + Queue 0 bring-up for ARM Mali-G710 MC10 CSF on GS201 (SYS-78).
 *
 * Boot ordering:
 *   NAMI_PHASE_GRAPHICS runs BEFORE rootfs mounts, so `mali_csffw*.bin` cannot
 *   be read synchronously in `mali_g710_startup()`. Instead, `mali_fw_start_loader()`
 *   spawns a background kernel thread that waits up to 30 seconds for rootfs and
 *   `/var/local/fw/mali_csffw.bin` (or fallback paths) via portable VFS KPIs
 *   (`nami_kpi_rootfs_ready`, `nami_kpi_vfs_context_kernel`, `vnode_open`,
 *   `vnode_getattr`, `vn_rdwr`, `vnode_close`), boots the MCU, initializes GLB
 *   + CSG0 Queue 0, attaches IRQs, and wakes any waiting `window_alloc`/`submit_v2`.
 *
 * Hardware sequences cross-checked against:
 *   - hackios-cheetah-27.2/drivers/board/lynx_mali.c (MIT / APSL-2.0)
 *   - Linux panthor (`drivers/gpu/drm/panthor/panthor_fw.c`, dual MIT / GPL-2.0)
 *
 * 100% portable KPI ABI v2 pure C (zero FROM_MACROS, zero private Apple exports).
 */
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include "mali_g710_internal.h"

extern kern_return_t thread_terminate(thread_t);

#define MALI_FW_WAIT_MAX_MS   30000u
#define MALI_FW_POLL_STEP_MS  100u

static const char *const k_fw_paths[] = {
	"/var/local/fw/mali_csffw.bin",
	"/var/local/fw/mali_csffw-r54p3.bin",
	"/private/var/local/fw/mali_csffw.bin",
	"/private/var/local/fw/mali_csffw-r54p3.bin",
	"/usr/lib/firmware/mali_csffw.bin",
};

static size_t
mali_round_page16k(size_t sz)
{
	return (sz + 0x3FFFu) & ~(size_t)0x3FFFu;
}

static void
mali_fw_remember_region(uint64_t va, vm_size_t size, vm_offset_t kva)
{
	if (g_mali.fw_region_count < MALI_FW_MAX_REGIONS) {
		uint32_t i = g_mali.fw_region_count++;
		g_mali.fw_regions[i].va   = va;
		g_mali.fw_regions[i].size = size;
		g_mali.fw_regions[i].kva  = kva;
	}
}

static void *
mali_fw_kernel_addr(uint64_t mcu_va)
{
	for (uint32_t i = 0u; i < g_mali.fw_region_count; i++) {
		uint64_t base = g_mali.fw_regions[i].va;
		vm_size_t sz  = g_mali.fw_regions[i].size;
		if (mcu_va >= base && (mcu_va - base) < (uint64_t)sz) {
			return (void *)(g_mali.fw_regions[i].kva + (vm_offset_t)(mcu_va - base));
		}
	}
	return NULL;
}

/* Wait for firmware output bits under `mask` to match input bits. */
bool
mali_fw_acked(volatile uint32_t *in, volatile uint32_t *out, uint32_t mask, uint32_t max_ms)
{
	if (in == NULL || out == NULL) {
		return false;
	}
	uint32_t want = *in & mask;
	for (uint32_t t = 0u; t <= max_ms; t++) {
		mali_from_gpu(out, 4u);
		if ((*out & mask) == want) {
			return true;
		}
		nami_kpi_delay_us(1000u);
	}
	return false;
}

/* ==========================================================================
 * Portable VFS Firmware File Reader
 * ========================================================================== */

static uint8_t *
mali_vfs_read_file(const char *path, size_t *out_size)
{
	if (!nami_kpi_rootfs_ready() || path == NULL || out_size == NULL) {
		return NULL;
	}
	vfs_context_t ctx = nami_kpi_vfs_context_kernel();
	if (ctx == NULL) {
		return NULL;
	}
	vnode_t vp = NULLVP;
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) != 0 || vp == NULLVP) {
		return NULL;
	}

	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	if (vnode_getattr(vp, &va, ctx) != 0 ||
	    va.va_data_size < MALI_FW_HEADER_SIZE ||
	    va.va_data_size > MALI_FW_MAX_BYTES) {
		(void)vnode_close(vp, FREAD, ctx);
		return NULL;
	}

	size_t sz = (size_t)va.va_data_size;
	uint8_t *buf = (uint8_t *)nami_kpi_alloc(sz);
	if (buf == NULL) {
		(void)vnode_close(vp, FREAD, ctx);
		return NULL;
	}

	int resid = 0;
	int err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)sz, 0, UIO_SYSSPACE, 0,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	(void)vnode_close(vp, FREAD, ctx);

	if (err != 0 || resid != 0) {
		nami_kpi_free(buf, sz);
		return NULL;
	}
	*out_size = sz;
	return buf;
}

/* ==========================================================================
 * GPU Reset, Coherency & L2 Power-On (GS201 Sequence)
 * ========================================================================== */

static bool
mali_hw_reset_and_l2_on_locked(void)
{
	mali_wr32(MALI_REG_GPU_IRQ_MASK, 0u);
	mali_wr32(MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);
	mali_wr32(MALI_REG_GPU_COMMAND, MALI_GPU_CMD_SOFT_RESET);
	if (!mali_wait_for(MALI_REG_GPU_IRQ_RAWSTAT, MALI_GPU_IRQ_RESET_COMPLETED,
	    MALI_GPU_IRQ_RESET_COMPLETED, 100000u)) {
		printf("NAMI MALI-G710: soft reset did not complete (rawstat=0x%x status=0x%x)\n",
		    mali_rd32(MALI_REG_GPU_IRQ_RAWSTAT), mali_rd32(MALI_REG_GPU_STATUS));
		return false;
	}
	mali_wr32(MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);

	/* Coherency NONE (non-snooped CPU <-> GPU DMA). */
	mali_wr32(MALI_REG_COHERENCY_ENABLE, MALI_COHERENCY_NONE);

	/*
	 * Program L2 slice hash ONLY if explicitly provided in DT (`l2-hash-values`).
	 * GS201 (`cheetah` / `lynx`) has no `l2-hash-values` and leaves L2_CONFIG / ASN_HASH untouched.
	 */
	if (g_mali.fdt.has_l2_hash) {
		mali_wr32(MALI_REG_ASN_HASH(0), g_mali.fdt.l2_hash_values[0]);
		mali_wr32(MALI_REG_ASN_HASH(1), g_mali.fdt.l2_hash_values[1]);
		mali_wr32(MALI_REG_ASN_HASH(2), g_mali.fdt.l2_hash_values[2]);
		mali_wr32(MALI_REG_L2_CONFIG, mali_rd32(MALI_REG_L2_CONFIG) | MALI_L2_CONFIG_HASH_ENABLE);
	}

	/* Power on L2 slices (the CSF MCU manages shader core power dynamically). */
	uint64_t l2_present = mali_rd64(MALI_REG_L2_PRESENT_LO);
	if (l2_present == 0ULL) {
		l2_present = g_mali.probe.l2_present;
	}
	mali_wr64(MALI_REG_L2_PWRON_LO, l2_present);
	if (!mali_wait_for(MALI_REG_L2_READY_LO, (uint32_t)l2_present, (uint32_t)l2_present, 100000u)) {
		printf("NAMI MALI-G710: L2 power-on timeout (ready=0x%llx present=0x%llx trans=0x%llx)\n",
		    (unsigned long long)mali_rd64(MALI_REG_L2_READY_LO),
		    (unsigned long long)l2_present,
		    (unsigned long long)mali_rd64(MALI_REG_L2_PWRTRANS_LO));
		return false;
	}
	return true;
}

/* ==========================================================================
 * Firmware Image Loading into AS0 + MCU Zone Mapping
 * ========================================================================== */

static bool
mali_fw_map_as0_region(uint64_t mcu_va, size_t size, uint64_t pte_attrs, vm_offset_t *kva_out)
{
	size_t alloc_sz = mali_round_page16k(size);
	vm_offset_t kva = 0u;
	kern_return_t kr = nami_kpi_alloc_contig(&kva, alloc_sz, MALI_GPU_PAGE_MASK, 0ULL,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA);
	if (kr != KERN_SUCCESS || kva == 0u) {
		return false;
	}

	nami_kpi_mtx_lock(g_mali.mmu_lock);
	for (size_t off = 0u; off < size; off += MALI_GPU_PAGE_SIZE) {
		uint64_t pa = nami_kpi_kvtophys(kva + off);
		if (!mali_mmu_map_page(g_mali.as0_root, mcu_va + off, pa, pte_attrs)) {
			nami_kpi_mtx_unlock(g_mali.mmu_lock);
			nami_kpi_kmem_free(kva, alloc_sz);
			return false;
		}
	}
	nami_kpi_mtx_unlock(g_mali.mmu_lock);

	nami_kpi_dcache_op((uint64_t)kva, alloc_sz, NAMI_DCACHE_CLEAN);
	mali_fw_remember_region(mcu_va, size, kva);
	if (kva_out != NULL) {
		*kva_out = kva;
	}
	return true;
}

static bool
mali_fw_load_image_locked(const uint8_t *fw, size_t fw_size)
{
	struct mali_g710_fw_header hdr;
	if (!mali_g710_fw_parse_header(fw, fw_size, &hdr)) {
		printf("NAMI MALI-G710: invalid CSF firmware header (%zu bytes)\n", fw_size);
		return false;
	}

	uint32_t cursor = MALI_FW_HEADER_SIZE;
	struct mali_g710_fw_entry ent;
	uint32_t sections = 0u;

	while (cursor < hdr.entries_end) {
		if (!mali_g710_fw_next_entry(fw, hdr.entries_end, &cursor, &ent)) {
			printf("NAMI MALI-G710: malformed CSF firmware entry at 0x%x\n", cursor);
			return false;
		}
		if (ent.type != MALI_FW_ENTRY_IFACE) {
			continue;
		}

		struct mali_g710_fw_iface sec;
		if (!mali_g710_fw_decode_iface(fw, fw_size, &ent, &sec)) {
			printf("NAMI MALI-G710: malformed interface section at 0x%x\n", ent.offset);
			return false;
		}
		if (sec.is_protected || sec.va_size == 0u) {
			continue;
		}

		size_t alloc_sz = mali_round_page16k(sec.va_size);
		vm_offset_t kva = 0u;
		kern_return_t kr = nami_kpi_alloc_contig(&kva, alloc_sz, MALI_GPU_PAGE_MASK, 0ULL,
		    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA);
		if (kr != KERN_SUCCESS || kva == 0u) {
			printf("NAMI MALI-G710: OOM allocating fw section va=0x%08x (%u B)\n",
			    sec.va_start, sec.va_size);
			return false;
		}
		if (sec.data_size > 0u) {
			memcpy((void *)kva, fw + sec.data_start, sec.data_size);
		}
		nami_kpi_dcache_op((uint64_t)kva, alloc_sz, NAMI_DCACHE_CLEAN);

		uint64_t attrs = ((sec.flags & MALI_FW_IF_WRITE) != 0u) ? MALI_PTE_RW : MALI_PTE_RO;
		if ((sec.flags & MALI_FW_IF_EXECUTE) == 0u) {
			attrs |= MALI_PTE_NX;
		}
		uint32_t attr_idx = (sec.cache_mode == 1u) ? MALI_ATTR_CACHED :
		    (sec.cache_mode == 3u) ? MALI_ATTR_SHARED : MALI_ATTR_NON_CACHEABLE;
		attrs |= ((uint64_t)attr_idx << 2);

		nami_kpi_mtx_lock(g_mali.mmu_lock);
		for (uint32_t off = 0u; off < sec.va_size; off += MALI_GPU_PAGE_SIZE) {
			uint64_t pa = nami_kpi_kvtophys(kva + off);
			if (!mali_mmu_map_page(g_mali.as0_root, (uint64_t)sec.va_start + off, pa, attrs)) {
				nami_kpi_mtx_unlock(g_mali.mmu_lock);
				printf("NAMI MALI-G710: OOM mapping fw section va=0x%08x\n", sec.va_start);
				return false;
			}
		}
		nami_kpi_mtx_unlock(g_mali.mmu_lock);

		mali_fw_remember_region(sec.va_start, sec.va_size, kva);
		if (sec.va_start == MALI_SHARED_IFACE_VA) {
			g_mali.shared_iface_kva  = kva;
			g_mali.shared_iface_size = sec.va_size;
		}
		sections++;
	}

	if (g_mali.shared_iface_kva == 0u) {
		printf("NAMI MALI-G710: firmware missing shared interface at 0x%08x\n",
		    MALI_SHARED_IFACE_VA);
		return false;
	}

	/*
	 * Map the MCU-visible zone (< 28-bit VA) BEFORE starting the MCU:
	 *   +0x00000 .. +0x0FFFF: CSG0 suspend buffer (64 KiB)
	 *   +0x10000 .. +0x11FFF: CSG0 Queue 0 user input (4 KiB) + user output (4 KiB)
	 */
	uint64_t mcu_zone_attrs = MALI_PTE_RW | MALI_PTE_NX | ((uint64_t)MALI_ATTR_CACHED << 2);
	if (!mali_fw_map_as0_region(MALI_MCU_ZONE_VA, MALI_MCU_ZONE_SIZE, mcu_zone_attrs,
	    &g_mali.mcu_zone_kva)) {
		printf("NAMI MALI-G710: OOM allocating MCU zone\n");
		return false;
	}
	g_mali.mcu_suspend_va = MALI_MCU_ZONE_VA;
	g_mali.mcu_user_io_va = MALI_MCU_ZONE_VA + MALI_SUSPEND_BUF_SIZE;
	g_mali.user_in  = (volatile uint32_t *)(g_mali.mcu_zone_kva + MALI_SUSPEND_BUF_SIZE);
	g_mali.user_out = (volatile uint32_t *)(g_mali.mcu_zone_kva + MALI_SUSPEND_BUF_SIZE + MALI_GPU_PAGE_SIZE);

	nami_kpi_mtx_lock(g_mali.mmu_lock);
	mali_mmu_clean_tree(g_mali.as0_root);
	nami_kpi_mtx_unlock(g_mali.mmu_lock);

	printf("NAMI MALI-G710: loaded %s (%zu B, hdr %u.%u, hash 0x%08x, %u sections)\n",
	    g_mali.fw_path, fw_size, hdr.major, hdr.minor, hdr.git_hash, sections);
	return true;
}

/* ==========================================================================
 * MCU Boot, Global Interface Setup, and CSG0 Queue 0 Startup
 * ========================================================================== */

static bool
mali_mcu_boot_and_glb_setup_locked(void)
{
	/* Program AS0 with firmware & MCU-zone page tables. */
	uint32_t as0 = MALI_REG_AS(0);
	if (!mali_wait_for(as0 + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u)) {
		printf("NAMI MALI-G710: AS0 busy before MCU start\n");
		return false;
	}
	mali_wr64(as0 + MALI_AS_TRANSCFG_LO, MALI_TRANSCFG_VALUE);
	mali_wr64(as0 + MALI_AS_TRANSTAB_LO, g_mali.as0_root_pa & MALI_PTE_ADDR_MASK);
	mali_wr64(as0 + MALI_AS_MEMATTR_LO, MALI_MEMATTR_TABLE);
	mali_wr32(as0 + MALI_AS_COMMAND, MALI_AS_CMD_UPDATE);
	if (!mali_wait_for(as0 + MALI_AS_STATUS, MALI_AS_STATUS_ACTIVE, 0u, 100000u)) {
		printf("NAMI MALI-G710: AS0 update timeout\n");
		return false;
	}

	mali_wr32(MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
	mali_wr32(MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
	mali_wr32(MALI_REG_GPU_IRQ_CLEAR, 0xFFFFFFFFu);

	/* Boot MCU in AUTO mode. */
	mali_wr32(MALI_REG_MCU_CONTROL, MALI_MCU_REQ_AUTO);
	if (!mali_wait_for(MALI_REG_MCU_STATUS, 3u, MALI_MCU_STATUS_ENABLED, 1000000u)) {
		printf("NAMI MALI-G710: MCU did not reach ENABLED (status=0x%x)\n",
		    mali_rd32(MALI_REG_MCU_STATUS));
		mali_log_faults("mcu-boot");
		return false;
	}

	/* Wait up to 1 s for firmware to populate GLB_VERSION at 0x04000000. */
	volatile uint32_t *glb = (volatile uint32_t *)g_mali.shared_iface_kva;
	for (uint32_t i = 0u; i < 100u; i++) {
		mali_from_gpu(glb, MALI_GPU_PAGE_SIZE);
		if (glb[MALI_GLB_VERSION_W] != 0u) {
			break;
		}
		nami_kpi_delay_us(10000u);
	}
	if (glb[MALI_GLB_VERSION_W] == 0u) {
		mali_flush_gpu();
		mali_from_gpu(glb, MALI_GPU_PAGE_SIZE);
	}
	if (glb[MALI_GLB_VERSION_W] == 0u) {
		printf("NAMI MALI-G710: shared interface stayed empty after MCU enable (pa=0x%llx w0..5=%x %x %x %x %x %x)\n",
		    (unsigned long long)nami_kpi_kvtophys(g_mali.shared_iface_kva),
		    glb[0], glb[1], glb[2], glb[3], glb[4], glb[5]);
		mali_log_faults("glb-empty");
		return false;
	}

	g_mali.glb_ctl          = (uint32_t *)g_mali.shared_iface_kva;
	g_mali.glb_version      = glb[MALI_GLB_VERSION_W];
	g_mali.glb_group_num    = glb[MALI_GLB_GROUP_NUM_W];
	g_mali.glb_group_stride = glb[MALI_GLB_GROUP_STRIDE_W];
	g_mali.glb_in           = (volatile uint32_t *)mali_fw_kernel_addr(glb[MALI_GLB_INPUT_VA_W]);
	g_mali.glb_out          = (volatile uint32_t *)mali_fw_kernel_addr(glb[MALI_GLB_OUTPUT_VA_W]);
	if (g_mali.glb_in == NULL || g_mali.glb_out == NULL) {
		printf("NAMI MALI-G710: GLB in/out VAs (0x%x/0x%x) outside firmware sections\n",
		    glb[MALI_GLB_INPUT_VA_W], glb[MALI_GLB_OUTPUT_VA_W]);
		return false;
	}

	mali_from_gpu(g_mali.glb_in, MALI_GPU_PAGE_SIZE);
	mali_from_gpu(g_mali.glb_out, MALI_GPU_PAGE_SIZE);

	/* 1. Enable GLB IRQ mask and issue GLB PING. */
	g_mali.glb_in[MALI_GLB_ACK_IRQ_MASK / 4u] = 0xFFFFFFFFu;
	g_mali.glb_in[MALI_GLB_REQ / 4u] ^= MALI_GLB_REQ_PING;
	mali_to_gpu(g_mali.glb_in, 64u);
	mali_ring_doorbell(0u);
	if (!mali_fw_acked(&g_mali.glb_in[MALI_GLB_REQ / 4u], &g_mali.glb_out[MALI_GLB_ACK / 4u],
	    MALI_GLB_REQ_PING, 200u)) {
		printf("NAMI MALI-G710: GLB ping timeout\n");
		mali_log_faults("glb-ping");
		return false;
	}

	/* 2. Advertise available shader core mask to MCU. */
	uint64_t shaders = mali_rd64(MALI_REG_SHADER_PRESENT_LO);
	if (shaders == 0ULL) {
		shaders = g_mali.probe.shader_present;
	}
	g_mali.glb_in[MALI_GLB_ALLOC_EN_LO / 4u] = (uint32_t)shaders;
	g_mali.glb_in[MALI_GLB_ALLOC_EN_HI / 4u] = (uint32_t)(shaders >> 32);
	g_mali.glb_in[MALI_GLB_REQ / 4u] ^= MALI_GLB_REQ_CFG_ALLOC_EN;
	mali_to_gpu(g_mali.glb_in, 64u);
	mali_ring_doorbell(0u);
	if (!mali_fw_acked(&g_mali.glb_in[MALI_GLB_REQ / 4u], &g_mali.glb_out[MALI_GLB_ACK / 4u],
	    MALI_GLB_REQ_CFG_ALLOC_EN, 200u)) {
		printf("NAMI MALI-G710: GLB ALLOC_EN ack timeout\n");
		return false;
	}

	/* 3. Configure firmware progress watchdog timer (2.5e9 cycles in 1024-cycle units). */
	g_mali.glb_in[MALI_GLB_PROGRESS_TIMER / 4u] = (uint32_t)(2500000000ULL / 1024ULL);
	g_mali.glb_in[MALI_GLB_REQ / 4u] ^= MALI_GLB_REQ_CFG_PROGRESS_TIMER;
	mali_to_gpu(g_mali.glb_in, 64u);
	mali_ring_doorbell(0u);
	if (!mali_fw_acked(&g_mali.glb_in[MALI_GLB_REQ / 4u], &g_mali.glb_out[MALI_GLB_ACK / 4u],
	    MALI_GLB_REQ_CFG_PROGRESS_TIMER, 200u)) {
		printf("NAMI MALI-G710: GLB PROGRESS_TIMER ack timeout\n");
		return false;
	}

	/*
	 * 4. Configure shader core power-off hysteresis timer in 1024-tick units at
	 *    24.576 MHz system timestamp (leaving shader power management to the MCU).
	 *    Honor DT `firmware_idle_hysteresis_time_ms` (60 ms on GS201 so shader
	 *    cores stay warm across 60/120 Hz frames instead of power-cycling every
	 *    frame), clamped safely to 5..200 ms; overridable via `namimali_pwroff_us`.
	 *    Optional boot-arg `namimali_hctl=1` powers tiler+shaders directly from host.
	 */
	uint32_t hctl = 0u;
	uint32_t pwroff_us = 10000u;
	if (g_mali.fdt.fw_idle_hyst_ms >= 5u && g_mali.fdt.fw_idle_hyst_ms <= 200u) {
		pwroff_us = g_mali.fdt.fw_idle_hyst_ms * 1000u;
	}
	(void)PE_parse_boot_argn("namimali_hctl", &hctl, sizeof(hctl));
	(void)PE_parse_boot_argn("namimali_pwroff_us", &pwroff_us, sizeof(pwroff_us));

	if (hctl == 0u) {
		uint64_t ticks = (((uint64_t)pwroff_us * 24576ULL) / 1000ULL + 1023ULL) >> 10;
		if (ticks == 0ULL) {
			ticks = 1ULL;
		} else if (ticks > 0x7FFFFFFFULL) {
			ticks = 0x7FFFFFFFULL;
		}
		g_mali.glb_in[MALI_GLB_PWROFF_TIMER / 4u] = (uint32_t)ticks;
		g_mali.glb_in[MALI_GLB_REQ / 4u] ^= MALI_GLB_REQ_CFG_PWROFF_TIMER;
		mali_to_gpu(g_mali.glb_in, 64u);
		mali_ring_doorbell(0u);
		if (!mali_fw_acked(&g_mali.glb_in[MALI_GLB_REQ / 4u], &g_mali.glb_out[MALI_GLB_ACK / 4u],
		    MALI_GLB_REQ_CFG_PWROFF_TIMER, 200u)) {
			printf("NAMI MALI-G710: GLB PWROFF_TIMER ack timeout\n");
			return false;
		}
	} else {
		g_mali.glb_in[MALI_GLB_PWROFF_TIMER / 4u] = 0u;
		g_mali.glb_in[MALI_GLB_REQ / 4u] ^= MALI_GLB_REQ_CFG_PWROFF_TIMER;
		mali_to_gpu(g_mali.glb_in, 64u);
		mali_ring_doorbell(0u);
		(void)mali_fw_acked(&g_mali.glb_in[MALI_GLB_REQ / 4u], &g_mali.glb_out[MALI_GLB_ACK / 4u],
		    MALI_GLB_REQ_CFG_PWROFF_TIMER, 200u);

		mali_wr64(MALI_REG_TILER_PWRON_LO, mali_rd64(MALI_REG_TILER_PRESENT_LO));
		mali_wr64(MALI_REG_SHADER_PWRON_LO, shaders);
		(void)mali_wait_for(MALI_REG_SHADER_READY_LO, (uint32_t)shaders, (uint32_t)shaders, 100000u);
		(void)mali_wait_for(MALI_REG_TILER_READY_LO, 1u, 1u, 100000u);

		uint64_t ready = mali_rd64(MALI_REG_SHADER_READY_LO);
		g_mali.glb_in[MALI_GLB_ALLOC_EN_LO / 4u] = (uint32_t)ready;
		g_mali.glb_in[MALI_GLB_ALLOC_EN_HI / 4u] = (uint32_t)(ready >> 32);
		g_mali.glb_in[MALI_GLB_REQ / 4u] ^= MALI_GLB_REQ_CFG_ALLOC_EN;
		mali_to_gpu(g_mali.glb_in, 64u);
		mali_ring_doorbell(0u);
		(void)mali_fw_acked(&g_mali.glb_in[MALI_GLB_REQ / 4u], &g_mali.glb_out[MALI_GLB_ACK / 4u],
		    MALI_GLB_REQ_CFG_ALLOC_EN, 200u);
	}

	printf("NAMI MALI-G710: MCU enabled, GLB v%u.%u.%u (%u groups, stride 0x%x), shaders=0x%llx\n",
	    g_mali.glb_version >> 24, (g_mali.glb_version >> 16) & 0xFFu, g_mali.glb_version & 0xFFFFu,
	    g_mali.glb_group_num, g_mali.glb_group_stride, (unsigned long long)shaders);
	return true;
}

static bool
mali_as1_alloc_ring_and_seqno_locked(void)
{
	if (g_mali.ring_kva != 0u && g_mali.seqno_kva != 0u) {
		return true;
	}

	vm_offset_t ring_kva = 0u;
	if (nami_kpi_alloc_contig(&ring_kva, MALI_RING_SIZE, MALI_GPU_PAGE_MASK, 0ULL,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) != KERN_SUCCESS || ring_kva == 0u) {
		return false;
	}

	vm_offset_t seq_kva = 0u;
	if (nami_kpi_alloc_contig(&seq_kva, 16384u, MALI_GPU_PAGE_MASK, 0ULL,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) != KERN_SUCCESS || seq_kva == 0u) {
		nami_kpi_kmem_free(ring_kva, MALI_RING_SIZE);
		return false;
	}

	uint64_t ring_va  = MALI_AS1_KVM_VA;
	uint64_t seqno_va = MALI_AS1_KVM_VA + 0x20000ULL;
	uint64_t attrs    = MALI_PTE_RW | MALI_PTE_NX | MALI_PTE_SH_OS | ((uint64_t)MALI_ATTR_CACHED << 2);

	nami_kpi_mtx_lock(g_mali.mmu_lock);
	for (uint32_t off = 0u; off < MALI_RING_SIZE; off += MALI_GPU_PAGE_SIZE) {
		uint64_t pa = nami_kpi_kvtophys(ring_kva + off);
		if (!mali_mmu_map_page(g_mali.as1_root, ring_va + off, pa, attrs)) {
			nami_kpi_mtx_unlock(g_mali.mmu_lock);
			nami_kpi_kmem_free(ring_kva, MALI_RING_SIZE);
			nami_kpi_kmem_free(seq_kva, 16384u);
			return false;
		}
	}
	if (!mali_mmu_map_page(g_mali.as1_root, seqno_va, nami_kpi_kvtophys(seq_kva), attrs)) {
		nami_kpi_mtx_unlock(g_mali.mmu_lock);
		nami_kpi_kmem_free(ring_kva, MALI_RING_SIZE);
		nami_kpi_kmem_free(seq_kva, 16384u);
		return false;
	}
	g_mali.as1_flush_pending = false;
	nami_kpi_mtx_unlock(g_mali.mmu_lock);

	g_mali.ring_kva  = ring_kva;
	g_mali.ring_va   = ring_va;
	g_mali.seqno_kva = seq_kva;
	g_mali.seqno_va  = seqno_va;
	g_mali.seqno_ptr = (volatile uint64_t *)seq_kva;

	/*
	 * Allocate ONE shared Valhall v10 tiler heap in AS1's kernel VA range:
	 *   - heap_ctx  (4 KiB at +0x40000): passed to HEAP_SET at CSG0 Queue 0 start
	 *   - heap_desc (96 KiB at +0x60000): tiler heap descriptor + 64 KiB geometry buffer
	 *   - 4 x 2 MiB chunks at +0x200000..+0x9FFFFF (2 MiB aligned, singly linked)
	 * Sharing one kernel-owned heap on CSG0 Queue 0 prevents multi-process HEAP_SET
	 * collisions across backboardd/SpringBoard/apps and restores cleanly on queue restart.
	 */
	const uint32_t chunk_sz = 2u << 20;
	const uint32_t desc_sz  = 0x18000u;
	const uint64_t ctx_va   = MALI_AS1_KVM_VA + 0x40000ULL;
	const uint64_t desc_va  = MALI_AS1_KVM_VA + 0x60000ULL;
	const uint64_t c0_va    = MALI_AS1_KVM_VA + 0x200000ULL;

	vm_offset_t ctx_kva = 0u, desc_kva = 0u;
	vm_offset_t ckva[4] = { 0u, 0u, 0u, 0u };
	bool heap_ok = true;

	if (nami_kpi_alloc_contig(&ctx_kva, 16384u, MALI_GPU_PAGE_MASK, 0ULL,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) != KERN_SUCCESS || ctx_kva == 0u) {
		heap_ok = false;
	}
	if (heap_ok && (nami_kpi_alloc_contig(&desc_kva, desc_sz, MALI_GPU_PAGE_MASK, 0ULL,
	    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) != KERN_SUCCESS || desc_kva == 0u)) {
		heap_ok = false;
	}
	for (uint32_t i = 0u; heap_ok && i < 4u; i++) {
		if (nami_kpi_alloc_contig(&ckva[i], chunk_sz, MALI_GPU_PAGE_MASK, 0ULL,
		    NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA) != KERN_SUCCESS || ckva[i] == 0u) {
			heap_ok = false;
		}
	}
	if (heap_ok) {
		nami_kpi_mtx_lock(g_mali.mmu_lock);
		if (!mali_mmu_map_page(g_mali.as1_root, ctx_va, nami_kpi_kvtophys(ctx_kva), attrs)) {
			heap_ok = false;
		}
		for (uint32_t off = 0u; heap_ok && off < desc_sz; off += MALI_GPU_PAGE_SIZE) {
			if (!mali_mmu_map_page(g_mali.as1_root, desc_va + off,
			    nami_kpi_kvtophys(desc_kva + off), attrs)) {
				heap_ok = false;
			}
		}
		for (uint32_t i = 0u; heap_ok && i < 4u; i++) {
			uint64_t va = c0_va + (uint64_t)i * chunk_sz;
			for (uint32_t off = 0u; heap_ok && off < chunk_sz; off += MALI_GPU_PAGE_SIZE) {
				if (!mali_mmu_map_page(g_mali.as1_root, va + off,
				    nami_kpi_kvtophys(ckva[i] + off), attrs)) {
					heap_ok = false;
				}
			}
		}
		g_mali.as1_flush_pending = false;
		nami_kpi_mtx_unlock(g_mali.mmu_lock);
	}
	if (heap_ok) {
		g_mali.heap_ctx_kva  = ctx_kva;
		g_mali.heap_ctx_va   = ctx_va;
		g_mali.heap_desc_kva = desc_kva;
		g_mali.heap_desc_va  = desc_va;
		for (uint32_t i = 0u; i < 4u; i++) {
			g_mali.heap_chunk_kva[i] = ckva[i];
			g_mali.heap_chunk_va[i]  = c0_va + (uint64_t)i * chunk_sz;
		}
		g_mali.heap_first_va = g_mali.heap_chunk_va[3];
		printf("NAMI MALI-G710: shared AS1 tiler heap ctx=0x%llx desc=0x%llx first=0x%llx (4x2MiB)\n",
		    (unsigned long long)g_mali.heap_ctx_va,
		    (unsigned long long)g_mali.heap_desc_va,
		    (unsigned long long)g_mali.heap_first_va);
	} else {
		for (uint32_t i = 0u; i < 4u; i++) {
			if (ckva[i] != 0u) {
				nami_kpi_kmem_free(ckva[i], chunk_sz);
			}
		}
		if (desc_kva != 0u) {
			nami_kpi_kmem_free(desc_kva, desc_sz);
		}
		if (ctx_kva != 0u) {
			nami_kpi_kmem_free(ctx_kva, 16384u);
		}
		printf("NAMI MALI-G710: shared AS1 tiler heap alloc failed (falling back to userland heap)\n");
	}
	return true;
}

static bool
mali_csg0_start_locked(void)
{
	vm_size_t iface_sz = (g_mali.shared_iface_size >= MALI_GPU_PAGE_SIZE)
	    ? g_mali.shared_iface_size : MALI_GPU_PAGE_SIZE;
	mali_from_gpu((void *)g_mali.shared_iface_kva, iface_sz);

	uint32_t *gc = g_mali.glb_ctl + MALI_GROUP_CONTROL_0 / 4u;
	uint32_t suspend_sz = gc[MALI_GROUP_SUSPEND_SIZE / 4u];
	uint32_t *sc = gc + MALI_STREAM_CONTROL_0 / 4u;

	g_mali.csg_in  = (volatile uint32_t *)mali_fw_kernel_addr(gc[MALI_GROUP_INPUT_VA / 4u]);
	g_mali.csg_out = (volatile uint32_t *)mali_fw_kernel_addr(gc[MALI_GROUP_OUTPUT_VA / 4u]);
	g_mali.cs_in   = (volatile uint32_t *)mali_fw_kernel_addr(sc[MALI_STREAM_INPUT_VA / 4u]);
	g_mali.cs_out  = (volatile uint32_t *)mali_fw_kernel_addr(sc[MALI_STREAM_OUTPUT_VA / 4u]);

	if (g_mali.csg_in == NULL || g_mali.csg_out == NULL ||
	    g_mali.cs_in == NULL || g_mali.cs_out == NULL) {
		printf("NAMI MALI-G710: CSG0/CS0 control blocks outside firmware sections\n");
		return false;
	}
	if (suspend_sz > MALI_SUSPEND_BUF_SIZE) {
		printf("NAMI MALI-G710: CSG0 suspend buffer (%u B) exceeds mapped %u B\n",
		    suspend_sz, MALI_SUSPEND_BUF_SIZE);
		return false;
	}

	/* Program AS1 with user + ring/seqno page tables. */
	mali_mmu_as_program(1u, g_mali.as1_root_pa);

	/*
	 * Seed Queue 0 ringbuffer with initial REQ_RESOURCE(all) + shared HEAP_SET at
	 * offset 0 and pad to a 64-byte cache line (holding resources & heap from stream
	 * start avoids idle resource stalls and multi-process HEAP_SET collisions).
	 */
	if (g_mali.heap_ctx_kva != 0u && g_mali.heap_desc_kva != 0u && g_mali.heap_first_va != 0ULL) {
		const uint32_t chunk_sz = 2u << 20;
		bzero((void *)g_mali.heap_ctx_kva, MALI_GPU_PAGE_SIZE);
		mali_to_gpu((void *)g_mali.heap_ctx_kva, MALI_GPU_PAGE_SIZE);
		for (uint32_t i = 0u; i < 4u; i++) {
			uint64_t *ch = (uint64_t *)g_mali.heap_chunk_kva[i];
			bzero(ch, 64u);
			ch[0] = (i == 0u) ? 0ULL
			    : ((g_mali.heap_chunk_va[i - 1u] & ~0xFFFULL) | (uint64_t)(chunk_sz >> 12));
			mali_to_gpu(ch, 64u);
		}
		uint32_t *hd = (uint32_t *)g_mali.heap_desc_kva;
		bzero(hd, 0x18000u);
		hd[0] = 9u | (2u << 4);
		hd[1] = chunk_sz;
		*(uint64_t *)&hd[2] = g_mali.heap_first_va;
		*(uint64_t *)&hd[4] = g_mali.heap_first_va + 64ULL;
		*(uint64_t *)&hd[6] = g_mali.heap_first_va + (uint64_t)chunk_sz;
		mali_to_gpu(hd, 0x18000u);
	}

	bzero((void *)g_mali.ring_kva, MALI_RING_SIZE);
	uint64_t *r = (uint64_t *)g_mali.ring_kva;
	r[0] = mali_csf_req_resource(0xFu);
	if (g_mali.heap_ctx_va != 0ULL) {
		r[1] = mali_csf_move48(0u, g_mali.heap_ctx_va);
		r[2] = (48ULL << 56); /* HEAP_SET */
	}
	g_mali.ring_insert = 64ULL;
	mali_to_gpu((void *)g_mali.ring_kva, MALI_RING_SIZE);

	*g_mali.seqno_ptr = g_mali.submitted_seq;
	mali_to_gpu(g_mali.seqno_ptr, 8u);

	bzero((void *)g_mali.user_in, MALI_GPU_PAGE_SIZE);
	bzero((void *)g_mali.user_out, MALI_GPU_PAGE_SIZE);
	*(volatile uint64_t *)g_mali.user_in = g_mali.ring_insert;
	mali_to_gpu(g_mali.user_in, MALI_GPU_PAGE_SIZE);
	mali_to_gpu(g_mali.user_out, MALI_GPU_PAGE_SIZE);

	/* Configure CS0 (Stream 0 of CSG0). */
	mali_from_gpu(g_mali.cs_in, 128u);
	mali_from_gpu(g_mali.cs_out, 128u);
	g_mali.cs_in[MALI_CS_BASE_LO / 4u]        = (uint32_t)g_mali.ring_va;
	g_mali.cs_in[MALI_CS_BASE_HI / 4u]        = (uint32_t)(g_mali.ring_va >> 32);
	g_mali.cs_in[MALI_CS_SIZE / 4u]           = MALI_RING_SIZE;
	g_mali.cs_in[MALI_CS_USER_INPUT_LO / 4u]  = g_mali.mcu_user_io_va;
	g_mali.cs_in[MALI_CS_USER_INPUT_HI / 4u]  = 0u;
	g_mali.cs_in[MALI_CS_USER_OUTPUT_LO / 4u] = g_mali.mcu_user_io_va + MALI_GPU_PAGE_SIZE;
	g_mali.cs_in[MALI_CS_USER_OUTPUT_HI / 4u] = 0u;
	g_mali.cs_in[MALI_CS_CONFIG / 4u]         = (MALI_USER_DOORBELL << 8) | 1u;
	g_mali.cs_in[MALI_CS_ACK_IRQ_MASK / 4u]   = 0xFFFFFFFFu;
	g_mali.cs_in[MALI_CS_REQ / 4u]            = (g_mali.cs_out[MALI_CS_ACK / 4u] & 0xC0000000u) |
	    MALI_CS_REQ_IDLE_BITS | MALI_CS_STATE_START;
	mali_to_gpu(g_mali.cs_in, 128u);

	/* Configure CSG0 slot 0 bound to AS1. */
	uint64_t shaders = mali_rd64(MALI_REG_SHADER_PRESENT_LO);
	if (shaders == 0ULL) {
		shaders = g_mali.probe.shader_present;
	}
	uint32_t cores = mali_g710_popcount64(shaders);
	if (cores == 0u) {
		cores = 1u;
	} else if (cores > 255u) {
		cores = 255u;
	}
	uint32_t tilers = (uint32_t)mali_rd64(MALI_REG_TILER_PRESENT_LO);
	if (tilers == 0u) {
		tilers = 1u;
	}

	mali_from_gpu(g_mali.csg_out, 64u);
	g_mali.csg_in[MALI_CSG_DB_REQ / 4u]           = g_mali.csg_out[MALI_CSG_DB_ACK / 4u] ^ 1u;
	g_mali.csg_in[MALI_CSG_ALLOW_COMPUTE_LO / 4u] = (uint32_t)shaders;
	g_mali.csg_in[MALI_CSG_ALLOW_COMPUTE_HI / 4u] = (uint32_t)(shaders >> 32);
	g_mali.csg_in[MALI_CSG_ALLOW_FRAGMENT_LO / 4u]= (uint32_t)shaders;
	g_mali.csg_in[MALI_CSG_ALLOW_FRAGMENT_HI / 4u]= (uint32_t)(shaders >> 32);
	g_mali.csg_in[MALI_CSG_ALLOW_OTHER / 4u]      = tilers;
	g_mali.csg_in[MALI_CSG_EP_REQ_LO / 4u]        = cores | (cores << 8) | (1u << 16) | (15u << 28);
	g_mali.csg_in[MALI_CSG_EP_REQ_HI / 4u]        = 0u;
	g_mali.csg_in[MALI_CSG_CONFIG / 4u]           = 1u; /* Address Space 1 */
	g_mali.csg_in[MALI_CSG_SUSPEND_BUF_LO / 4u]   = g_mali.mcu_suspend_va;
	g_mali.csg_in[MALI_CSG_SUSPEND_BUF_HI / 4u]   = 0u;
	g_mali.csg_in[MALI_CSG_ACK_IRQ_MASK / 4u]     = 0xFFFFFFFFu;
	g_mali.csg_in[MALI_CSG_REQ / 4u]              = (g_mali.csg_in[MALI_CSG_REQ / 4u] & ~MALI_CSG_STATE_MASK) |
	    MALI_CSG_STATE_START;
	mali_to_gpu(g_mali.csg_in, 128u);

	mali_from_gpu(g_mali.glb_out, 64u);
	g_mali.glb_in[MALI_GLB_DB_REQ / 4u] = (g_mali.glb_in[MALI_GLB_DB_REQ / 4u] & ~1u) |
	    ((g_mali.glb_out[MALI_GLB_DB_ACK / 4u] ^ 1u) & 1u);
	mali_to_gpu(g_mali.glb_in, 64u);
	mali_ring_doorbell(0u);

	if (!mali_fw_acked(&g_mali.csg_in[MALI_CSG_REQ / 4u], &g_mali.csg_out[MALI_CSG_ACK / 4u],
	    MALI_CSG_STATE_MASK, 200u)) {
		printf("NAMI MALI-G710: CSG0 did not start\n");
		mali_log_faults("csg0-start");
		return false;
	}
	if (!mali_fw_acked(&g_mali.cs_in[MALI_CS_REQ / 4u], &g_mali.cs_out[MALI_CS_ACK / 4u],
	    MALI_CS_STATE_MASK, 200u)) {
		printf("NAMI MALI-G710: CS0 queue did not start\n");
		mali_log_faults("cs0-start");
		return false;
	}

	g_mali.csg_idle = false;
	return true;
}

/*
 * Terminate and restart CSG0 Queue 0 after a fatal CS error or AS1 page fault.
 * Advances `*seqno_ptr` to `submitted_seq` so waiters unblock cleanly and records a recovery.
 * Caller must hold `g_mali.gpu_lock`.
 */
bool
mali_csg0_restart_locked(void)
{
	if (g_mali.csg_in == NULL || g_mali.csg_out == NULL || g_mali.glb_in == NULL || g_mali.glb_out == NULL) {
		return false;
	}

	__atomic_fetch_add(&g_mali.recoveries_total, 1ULL, __ATOMIC_RELAXED);

	mali_from_gpu(g_mali.csg_out, 64u);
	g_mali.csg_in[MALI_CSG_REQ / 4u] = (g_mali.csg_in[MALI_CSG_REQ / 4u] & ~MALI_CSG_STATE_MASK) |
	    MALI_CSG_STATE_TERMINATE;
	mali_to_gpu(g_mali.csg_in, 64u);

	mali_from_gpu(g_mali.glb_out, 64u);
	g_mali.glb_in[MALI_GLB_DB_REQ / 4u] = (g_mali.glb_in[MALI_GLB_DB_REQ / 4u] & ~1u) |
	    ((g_mali.glb_out[MALI_GLB_DB_ACK / 4u] ^ 1u) & 1u);
	mali_to_gpu(g_mali.glb_in, 64u);
	mali_ring_doorbell(0u);
	(void)mali_fw_acked(&g_mali.csg_in[MALI_CSG_REQ / 4u], &g_mali.csg_out[MALI_CSG_ACK / 4u],
	    MALI_CSG_STATE_MASK, 200u);

	uint32_t done_f = (uint32_t)(g_mali.submitted_seq & MALI_FENCE_SEQ_MASK);
	__atomic_store_n(&g_mali.completed_fence, done_f, __ATOMIC_RELEASE);

	bool ok = mali_csg0_start_locked();
	mali_wr32(MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
	thread_wakeup((event_t)&g_mali.fence_chan);
	printf("NAMI MALI-G710: CSG0 restarted (%s, recoveries=%llu)\n",
	    ok ? "ok" : "FAILED",
	    (unsigned long long)__atomic_load_n(&g_mali.recoveries_total, __ATOMIC_RELAXED));
	return ok;
}

/* ==========================================================================
 * Deferred Firmware Loader Thread & Synchronization Helper
 * ========================================================================== */

static void
mali_fw_loader_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint8_t *fw_buf = NULL;
	size_t fw_size = 0u;

	for (uint32_t elapsed = 0u; elapsed < MALI_FW_WAIT_MAX_MS; elapsed += MALI_FW_POLL_STEP_MS) {
		if (nami_kpi_rootfs_ready()) {
			for (size_t i = 0u; i < sizeof(k_fw_paths) / sizeof(k_fw_paths[0]); i++) {
				fw_buf = mali_vfs_read_file(k_fw_paths[i], &fw_size);
				if (fw_buf != NULL) {
					mali_g710_copy_str(g_mali.fw_path, sizeof(g_mali.fw_path), k_fw_paths[i]);
					break;
				}
			}
			if (fw_buf != NULL) {
				break;
			}
		}
		nami_kpi_sleep_ms(MALI_FW_POLL_STEP_MS);
	}

	if (fw_buf == NULL) {
		printf("NAMI MALI-G710: CSF firmware not found after %u s (tried /var/local/fw/mali_csffw.bin)\n",
		    MALI_FW_WAIT_MAX_MS / 1000u);
		__atomic_store_n(&g_mali.fw_failed, 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&g_mali.fw_loading, 0u, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&g_mali.fw_wait_chan);
		(void)thread_terminate(current_thread());
		thread_block(THREAD_CONTINUE_NULL);
		return;
	}

	nami_kpi_mtx_lock(g_mali.gpu_lock);

	bool ok = mali_hw_reset_and_l2_on_locked();
	if (ok) {
		ok = mali_fw_load_image_locked(fw_buf, fw_size);
	}
	nami_kpi_free(fw_buf, fw_size);
	fw_buf = NULL;

	if (ok) {
		__atomic_store_n(&g_mali.fw_ready, 1u, __ATOMIC_RELEASE);
		ok = mali_mcu_boot_and_glb_setup_locked();
	}
	if (ok) {
		ok = mali_as1_alloc_ring_and_seqno_locked();
	}
	if (ok) {
		ok = mali_csg0_start_locked();
	}

	if (ok) {
		mali_attach_irqs();
		__atomic_store_n(&g_mali.mcu_ready, 1u, __ATOMIC_RELEASE);
		printf("NAMI MALI-G710: CSF MCU & CSG0 Queue 0 ready (ring=0x%llx seqno=0x%llx)\n",
		    (unsigned long long)g_mali.ring_va, (unsigned long long)g_mali.seqno_va);
	} else {
		__atomic_store_n(&g_mali.fw_failed, 1u, __ATOMIC_RELEASE);
		printf("NAMI MALI-G710: CSF MCU bring-up failed\n");
	}

	nami_kpi_mtx_unlock(g_mali.gpu_lock);

	__atomic_store_n(&g_mali.fw_loading, 0u, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&g_mali.fw_wait_chan);
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

int
mali_fw_start_loader(void)
{
	__atomic_store_n(&g_mali.fw_loading, 1u, __ATOMIC_RELEASE);
	thread_t th = THREAD_NULL;
	kern_return_t kr = kernel_thread_start(mali_fw_loader_thread, NULL, &th);
	if (kr != KERN_SUCCESS || th == THREAD_NULL) {
		__atomic_store_n(&g_mali.fw_loading, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&g_mali.fw_failed, 1u, __ATOMIC_RELEASE);
		printf("NAMI MALI-G710: failed to start firmware loader thread (%d)\n", (int)kr);
		return ENOMEM;
	}
	thread_deallocate(th);
	return 0;
}

/*
 * Wait up to `timeout_ms` for the deferred firmware loader to finish booting the MCU.
 * Returns true if MCU + CSG0 Queue 0 are ready; returns immediately when already ready or failed.
 */
bool
mali_ensure_ready(uint32_t timeout_ms)
{
	if (__atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) != 0u) {
		return true;
	}
	if (__atomic_load_n(&g_mali.fw_failed, __ATOMIC_ACQUIRE) != 0u ||
	    __atomic_load_n(&g_mali.fw_loading, __ATOMIC_ACQUIRE) == 0u ||
	    timeout_ms == 0u) {
		return __atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) != 0u;
	}

	uint64_t dl = 0ULL;
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &dl);
	while (__atomic_load_n(&g_mali.fw_loading, __ATOMIC_ACQUIRE) != 0u) {
		uint64_t now = mach_absolute_time();
		if (now >= dl) {
			break;
		}
		uint64_t slice = 0ULL;
		clock_interval_to_deadline(50u, NSEC_PER_MSEC, &slice);
		if (slice > dl) {
			slice = dl;
		}
		(void)assert_wait_deadline((event_t)&g_mali.fw_wait_chan, THREAD_UNINT, slice);
		if (__atomic_load_n(&g_mali.fw_loading, __ATOMIC_ACQUIRE) == 0u) {
			(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
	return __atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) != 0u;
}

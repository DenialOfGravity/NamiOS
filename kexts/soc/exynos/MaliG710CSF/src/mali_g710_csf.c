/*
 * mali_g710_csf.c — Standalone portable pure-C ARM Mali-G710 MC10 CSF
 * (Valhall v10) kernel GPU driver for Google Tensor G2 (GS201 / Pixel 7 Pro
 * `cheetah`) and Exynos SoCs (SYS-78).
 *
 * Out-of-tree (`in_tree = false`), `class = "portable"`, KPI ABI v2, zero
 * peer kext dependencies (`depends = []`), zero `FROM_MACROS`, zero private
 * Apple exports, zero hardcoded board physical addresses.
 *
 * Reference hardware sequences cross-checked against:
 *   - hackios-cheetah-27.2/drivers/board/lynx_mali.c (MIT / APSL-2.0)
 *   - Linux panthor (dual MIT / GPL-2.0)
 *   - NamiOS portable GPU ops ABI (`core/nami_gpu.h`, `NamiAccelerator.cpp`)
 *
 * Safety:
 *   - Discovers `/mali@...`, GIC SPI INTIDs (`JOB`/`MMU`/`GPU`), and both
 *     Exynos G3D power domains (`pd-g3d` and `pd-embedded_g3d`) dynamically
 *     from live FDT.
 *   - Checks BOTH `pd-g3d` (+0x04 status bit 0) AND `pd-embedded_g3d` (+0x04
 *     status bit 0) BEFORE mapping or reading ANY GPU control register,
 *     preventing AXI bus hangs when G3D is powered off.
 *   - Supports `namimali=0` boot-arg to disable cleanly.
 *   - Cleanly declines on non-Mali boards (Pixel 5 / Qualcomm, QEMU virt).
 */
#include "mali_g710_internal.h"

extern int  proc_selfpid(void);
extern void nami_shared_event_signal(void *ev, uint64_t value);
extern void nami_shared_event_release(void *ev);

struct mali_g710_state g_mali;

/* ==========================================================================
 * Bounded Probe MMIO Read Callback & Temporary PMU Window Cleanup
 * ========================================================================== */

static uint32_t
mali_g710_io_rd32(void *ctx, uint32_t space, uint32_t off)
{
	const struct mali_g710_state *st = (const struct mali_g710_state *)ctx;
	vm_offset_t va = 0u;

	switch (space) {
	case MALI_G710_SPACE_PD_G3D:
		if (st->pd_g3d_page_va != 0u &&
		    (uint64_t)st->pd_g3d_page_off + (uint64_t)off + 4u <= MALI_GPU_CTRL_PAGE_SIZE) {
			va = st->pd_g3d_page_va + st->pd_g3d_page_off + off;
		}
		break;
	case MALI_G710_SPACE_PD_EMB:
		if (st->pd_emb_page_va != 0u &&
		    (uint64_t)st->pd_emb_page_off + (uint64_t)off + 4u <= MALI_GPU_CTRL_PAGE_SIZE) {
			va = st->pd_emb_page_va + st->pd_emb_page_off + off;
		}
		break;
	case MALI_G710_SPACE_GPU:
		if (st->gpu_va != 0u && off + 4u <= MALI_GPU_CTRL_PAGE_SIZE) {
			va = st->gpu_va + off;
		}
		break;
	default:
		break;
	}

	if (va == 0u) {
		return 0u;
	}
	uint32_t v = *(volatile uint32_t *)va;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static const struct mali_g710_io_ops g_mali_io_ops = {
	.rd32 = mali_g710_io_rd32,
};

static void
mali_unmap_pd_windows(struct mali_g710_state *st)
{
	if (st->pd_emb_page_va != 0u) {
		nami_kpi_io_unmap(st->pd_emb_page_va, MALI_GPU_CTRL_PAGE_SIZE);
		st->pd_emb_page_va  = 0u;
		st->pd_emb_page_off = 0u;
	}
	if (st->pd_g3d_page_va != 0u) {
		nami_kpi_io_unmap(st->pd_g3d_page_va, MALI_GPU_CTRL_PAGE_SIZE);
		st->pd_g3d_page_va  = 0u;
		st->pd_g3d_page_off = 0u;
	}
}

static void
mali_unmap_gpu_windows(struct mali_g710_state *st)
{
	if (st->doorbell_va != 0u) {
		nami_kpi_io_unmap(st->doorbell_va, MALI_GPU_DOORBELL_MAP_SIZE);
		st->doorbell_va = 0u;
	}
	if (st->gpu_va != 0u) {
		nami_kpi_io_unmap(st->gpu_va, MALI_GPU_MMIO_SIZE);
		st->gpu_va = 0u;
	}
}

/* ==========================================================================
 * GPU Cache Maintenance & Fault Diagnostics
 * ========================================================================== */

void
mali_flush_gpu(void)
{
	if (g_mali.gpu_va == 0u) {
		return;
	}
	mali_wr32(MALI_REG_GPU_IRQ_CLEAR, MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED);
	mali_wr32(MALI_REG_GPU_COMMAND, MALI_GPU_CMD_FLUSH_L2_LSC);
	(void)mali_wait_for(MALI_REG_GPU_IRQ_RAWSTAT, MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED,
	    MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED, 100000u);
	mali_wr32(MALI_REG_GPU_IRQ_CLEAR, MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED);
}

void
mali_log_faults(const char *when)
{
	if (g_mali.gpu_va == 0u) {
		return;
	}
	uint32_t as0 = MALI_REG_AS(0);
	uint32_t as1 = MALI_REG_AS(1);
	printf("NAMI MALI-G710: %s: GPU_STATUS=0x%x GPU_IRQ=0x%x FAULT=0x%x@0x%llx "
	    "MMU_IRQ=0x%x AS0=0x%x@0x%llx AS1=0x%x@0x%llx JOB_IRQ=0x%x MCU=0x%x\n",
	    when != NULL ? when : "fault",
	    mali_rd32(MALI_REG_GPU_STATUS),
	    mali_rd32(MALI_REG_GPU_IRQ_RAWSTAT),
	    mali_rd32(MALI_REG_GPU_FAULTSTATUS),
	    (unsigned long long)mali_rd64(MALI_REG_GPU_FAULTADDRESS_LO),
	    mali_rd32(MALI_REG_MMU_IRQ_RAWSTAT),
	    mali_rd32(as0 + MALI_AS_FAULTSTATUS),
	    (unsigned long long)mali_rd64(as0 + MALI_AS_FAULTADDRESS_LO),
	    mali_rd32(as1 + MALI_AS_FAULTSTATUS),
	    (unsigned long long)mali_rd64(as1 + MALI_AS_FAULTADDRESS_LO),
	    mali_rd32(MALI_REG_JOB_IRQ_RAWSTAT),
	    mali_rd32(MALI_REG_MCU_STATUS));
}

/* ==========================================================================
 * GICv3 Interrupt Handlers (JOB / MMU / GPU) via nami_kpi_irq_attach()
 * ========================================================================== */

static void
mali_job_irq_handler(__unused void *arg)
{
	uint32_t st = mali_rd32(MALI_REG_JOB_IRQ_STATUS) | mali_rd32(MALI_REG_JOB_IRQ_RAWSTAT);
	if (st == 0u) {
		if (__atomic_fetch_add(&g_mali.job_irq_empty_run, 1u, __ATOMIC_RELAXED) > 100000u) {
			mali_wr32(MALI_REG_JOB_IRQ_MASK, 0u);
			nami_kpi_irq_set_mask(g_mali.fdt.irq_job, true);
		}
		return;
	}
	__atomic_store_n(&g_mali.job_irq_empty_run, 0u, __ATOMIC_RELAXED);
	mali_wr32(MALI_REG_JOB_IRQ_CLEAR, st);
	__atomic_fetch_add(&g_mali.irqs_job, 1ULL, __ATOMIC_RELEASE);

	thread_wakeup((event_t)&g_mali.fence_chan);
	const struct nami_display_gpu_ops *disp = nami_display_gpu();
	if (disp != NULL && disp->gpu_progress != NULL) {
		disp->gpu_progress();
	}
	nami_surface_gpu_kick();
	if (__atomic_load_n(&g_mali.event_active_count, __ATOMIC_RELAXED) != 0u) {
		thread_wakeup((event_t)&g_mali.event_chan);
	}
}

static void
mali_mmu_irq_handler(__unused void *arg)
{
	uint32_t st = mali_rd32(MALI_REG_MMU_IRQ_STATUS);
	if (st == 0u) {
		return;
	}
	/* Only page-fault bits [15:0] are masked in; record for thread recovery and clear. */
	if ((st & 0x0000FFFFu) != 0u) {
		__atomic_fetch_or(&g_mali.mmu_fault_pending, st & 0x0000FFFFu, __ATOMIC_RELEASE);
		__atomic_fetch_add(&g_mali.faults_total, 1ULL, __ATOMIC_RELAXED);
		thread_wakeup((event_t)&g_mali.fence_chan);
	}
	mali_wr32(MALI_REG_MMU_IRQ_CLEAR, st);
	__atomic_fetch_add(&g_mali.irqs_mmu, 1ULL, __ATOMIC_RELAXED);
	if (__atomic_fetch_add(&g_mali.mmu_irq_storm, 1u, __ATOMIC_RELAXED) > 2000u) {
		mali_wr32(MALI_REG_MMU_IRQ_MASK, 0u);
		nami_kpi_irq_set_mask(g_mali.fdt.irq_mmu, true);
	}
}

static void
mali_gpu_irq_handler(__unused void *arg)
{
	uint32_t st = mali_rd32(MALI_REG_GPU_IRQ_STATUS);
	if (st == 0u) {
		return;
	}
	uint32_t fault_bits = st & (MALI_GPU_IRQ_FAULT | MALI_GPU_IRQ_FAULT_MULTIPLE);
	if (fault_bits != 0u) {
		mali_wr32(MALI_REG_GPU_IRQ_CLEAR, fault_bits);
		__atomic_fetch_add(&g_mali.irqs_gpu, 1ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&g_mali.faults_total, 1ULL, __ATOMIC_RELAXED);
		thread_wakeup((event_t)&g_mali.fence_chan);
		if (__atomic_fetch_add(&g_mali.gpu_irq_storm, 1u, __ATOMIC_RELAXED) > 2000u) {
			mali_wr32(MALI_REG_GPU_IRQ_MASK, 0u);
			nami_kpi_irq_set_mask(g_mali.fdt.irq_gpu, true);
		}
	}
}

void
mali_attach_irqs(void)
{
	uint32_t irq_on = 1u;
	(void)PE_parse_boot_argn("namimali_irq", &irq_on, sizeof(irq_on));
	if (irq_on == 0u) {
		return;
	}

	mali_wr32(MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
	mali_wr32(MALI_REG_MMU_IRQ_CLEAR, 0xFFFFFFFFu);
	mali_wr32(MALI_REG_GPU_IRQ_CLEAR, MALI_GPU_IRQ_FAULT | MALI_GPU_IRQ_FAULT_MULTIPLE);

	if (g_mali.fdt.irq_job != 0u && !g_mali.job_irq_attached) {
		if (nami_kpi_irq_attach(g_mali.fdt.irq_job, NAMI_IRQ_LEVEL_HIGH,
		    mali_job_irq_handler, NULL) == 0) {
			g_mali.job_irq_attached = true;
			mali_wr32(MALI_REG_JOB_IRQ_MASK, 0xFFFFFFFFu);
		}
	}
	if (g_mali.fdt.irq_mmu != 0u && !g_mali.mmu_irq_attached) {
		if (nami_kpi_irq_attach(g_mali.fdt.irq_mmu, NAMI_IRQ_LEVEL_HIGH,
		    mali_mmu_irq_handler, NULL) == 0) {
			g_mali.mmu_irq_attached = true;
			/* Mask page-fault bits [15:0] only; bus-fault bits [31:16] are left masked. */
			mali_wr32(MALI_REG_MMU_IRQ_MASK, 0x0000FFFFu);
		}
	}
	if (g_mali.fdt.irq_gpu != 0u && !g_mali.gpu_irq_attached) {
		if (nami_kpi_irq_attach(g_mali.fdt.irq_gpu, NAMI_IRQ_LEVEL_HIGH,
		    mali_gpu_irq_handler, NULL) == 0) {
			g_mali.gpu_irq_attached = true;
			mali_wr32(MALI_REG_GPU_IRQ_MASK, MALI_GPU_IRQ_FAULT | MALI_GPU_IRQ_FAULT_MULTIPLE);
		}
	}
	printf("NAMI MALI-G710: IRQs attached job=%u(%d) mmu=%u(%d) gpu=%u(%d)\n",
	    g_mali.fdt.irq_job, g_mali.job_irq_attached ? 1 : 0,
	    g_mali.fdt.irq_mmu, g_mali.mmu_irq_attached ? 1 : 0,
	    g_mali.fdt.irq_gpu, g_mali.gpu_irq_attached ? 1 : 0);
}

/* ==========================================================================
 * CSG0 Event Acknowledgement, Fault Handling & Fence Progress
 * ========================================================================== */

static void
mali_ack_csg0_events_locked(void)
{
	if (g_mali.csg_in == NULL || g_mali.csg_out == NULL) {
		return;
	}
	const uint32_t mask = MALI_CSG_SYNC_UPDATE | MALI_CSG_REQ_IDLE;
	mali_from_gpu(g_mali.csg_out, 64u);

	uint32_t req = g_mali.csg_in[MALI_CSG_REQ / 4u];
	uint32_t ack = g_mali.csg_out[MALI_CSG_ACK / 4u];
	uint32_t irq_req = g_mali.csg_out[MALI_CSG_IRQ_REQ / 4u];
	if (((req ^ ack) & mask) == 0u && g_mali.csg_in[MALI_CSG_IRQ_ACK / 4u] == irq_req) {
		return;
	}
	if (((req ^ ack) & MALI_CSG_REQ_IDLE) != 0u) {
		g_mali.csg_idle = true;
	}
	g_mali.csg_in[MALI_CSG_IRQ_ACK / 4u] = irq_req;
	g_mali.csg_in[MALI_CSG_REQ / 4u] = (req & ~mask) | (ack & mask);
	mali_to_gpu(g_mali.csg_in, 64u);

	mali_from_gpu(g_mali.glb_out, 64u);
	g_mali.glb_in[MALI_GLB_DB_REQ / 4u] = (g_mali.glb_in[MALI_GLB_DB_REQ / 4u] & ~1u) |
	    ((g_mali.glb_out[MALI_GLB_DB_ACK / 4u] ^ 1u) & 1u);
	mali_to_gpu(g_mali.glb_in, 64u);
	mali_ring_doorbell(0u);
}

static void
mali_check_faults_locked(void)
{
	/* Check AS1 page fault (bit 1 of MMU_IRQ_RAWSTAT or latched by MMU IRQ handler). */
	uint32_t mmu_raw = mali_rd32(MALI_REG_MMU_IRQ_RAWSTAT);
	uint32_t mmu_latched = __atomic_exchange_n(&g_mali.mmu_fault_pending, 0u, __ATOMIC_ACQ_REL);
	if (((mmu_raw | mmu_latched) & (1u << 1)) != 0u) {
		uint32_t as1 = MALI_REG_AS(1);
		printf("NAMI MALI-G710: AS1 page fault status=0x%x addr=0x%llx; restarting CSG0\n",
		    mali_rd32(as1 + MALI_AS_FAULTSTATUS),
		    (unsigned long long)mali_rd64(as1 + MALI_AS_FAULTADDRESS_LO));
		__atomic_fetch_add(&g_mali.faults_total, 1ULL, __ATOMIC_RELAXED);
		mali_wr32(MALI_REG_MMU_IRQ_CLEAR, (1u << 1));
		mali_mmu_as_disable(1u);
		(void)mali_csg0_restart_locked();
		return;
	}

	if (g_mali.cs_in == NULL || g_mali.cs_out == NULL) {
		return;
	}
	mali_from_gpu(g_mali.cs_out, 256u);
	uint32_t events = g_mali.cs_in[MALI_CS_REQ / 4u] ^ g_mali.cs_out[MALI_CS_ACK / 4u];
	if ((events & MALI_CS_FATAL_BIT) != 0u) {
		printf("NAMI MALI-G710: CS0 fatal=0x%x info=0x%x%08x cmd=0x%x%08x; restarting CSG0\n",
		    g_mali.cs_out[MALI_CS_FATAL / 4u],
		    g_mali.cs_out[MALI_CS_FATAL_INFO_HI / 4u],
		    g_mali.cs_out[MALI_CS_FATAL_INFO_LO / 4u],
		    g_mali.cs_out[MALI_CS_STATUS_CMD_PTR_HI / 4u],
		    g_mali.cs_out[MALI_CS_STATUS_CMD_PTR_LO / 4u]);
		__atomic_fetch_add(&g_mali.faults_total, 1ULL, __ATOMIC_RELAXED);
		mali_log_faults("cs0-fatal");
		(void)mali_csg0_restart_locked();
		return;
	}
	if ((events & MALI_CS_FAULT_BIT) != 0u) {
		printf("NAMI MALI-G710: CS0 recoverable fault=0x%x info=0x%x%08x\n",
		    g_mali.cs_out[MALI_CS_FAULT / 4u],
		    g_mali.cs_out[MALI_CS_FAULT_INFO_HI / 4u],
		    g_mali.cs_out[MALI_CS_FAULT_INFO_LO / 4u]);
		__atomic_fetch_add(&g_mali.faults_total, 1ULL, __ATOMIC_RELAXED);
		g_mali.cs_in[MALI_CS_REQ / 4u] = (g_mali.cs_in[MALI_CS_REQ / 4u] & ~MALI_CS_FAULT_BIT) |
		    (g_mali.cs_out[MALI_CS_ACK / 4u] & MALI_CS_FAULT_BIT);
		mali_to_gpu(g_mali.cs_in, 64u);
		mali_from_gpu(g_mali.csg_out, 64u);
		g_mali.csg_in[MALI_CSG_DB_REQ / 4u] = (g_mali.csg_in[MALI_CSG_DB_REQ / 4u] & ~1u) |
		    ((g_mali.csg_out[MALI_CSG_DB_ACK / 4u] ^ 1u) & 1u);
		g_mali.csg_in[MALI_CSG_IRQ_ACK / 4u] = g_mali.csg_out[MALI_CSG_IRQ_REQ / 4u];
		mali_to_gpu(g_mali.csg_in, 64u);
		mali_from_gpu(g_mali.glb_out, 64u);
		g_mali.glb_in[MALI_GLB_DB_REQ / 4u] = (g_mali.glb_in[MALI_GLB_DB_REQ / 4u] & ~1u) |
		    ((g_mali.glb_out[MALI_GLB_DB_ACK / 4u] ^ 1u) & 1u);
		mali_to_gpu(g_mali.glb_in, 64u);
		mali_ring_doorbell(0u);
		mali_ring_doorbell(MALI_USER_DOORBELL);
	}
}

static uint32_t
mali_poll_completed_locked(bool need_flush)
{
	if (__atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) == 0u || g_mali.seqno_ptr == NULL) {
		return __atomic_load_n(&g_mali.completed_fence, __ATOMIC_ACQUIRE);
	}

	if (need_flush) {
		mali_flush_gpu();
		mali_check_faults_locked();
		mali_ack_csg0_events_locked();
	}

	mali_from_gpu(g_mali.seqno_ptr, 8u);
	uint64_t seq = *g_mali.seqno_ptr;
	uint32_t f = (uint32_t)(seq & MALI_FENCE_SEQ_MASK);
	uint32_t prev = __atomic_load_n(&g_mali.completed_fence, __ATOMIC_ACQUIRE);
	uint32_t cur = prev;
	if (f != 0u && (prev == 0u || mali_g710_fence_seq_done(f, prev))) {
		__atomic_store_n(&g_mali.completed_fence, f, __ATOMIC_RELEASE);
		cur = f;
	}
	if (need_flush && cur != 0u) {
		/*
		 * Note: GPU may have completed `cur` AFTER the earlier `mali_flush_gpu()`,
		 * so if `cur` was not yet flushed, flush once more so every render-target
		 * pixel written before `cur` is guaranteed out of Mali L2/LSC into DRAM.
		 */
		uint32_t prev_fl = __atomic_load_n(&g_mali.flushed_fence, __ATOMIC_ACQUIRE);
		if (prev_fl == 0u || !mali_g710_fence_seq_done(prev_fl, cur)) {
			if (cur != prev) {
				mali_flush_gpu();
			}
			__atomic_store_n(&g_mali.flushed_fence, cur, __ATOMIC_RELEASE);
		}
	}
	return cur;
}

static bool
mali_fence_done(uint32_t fence)
{
	if ((fence & MALI_FENCE_SEQ_MASK) == 0u) {
		return true;
	}
	uint32_t done = __atomic_load_n(&g_mali.completed_fence, __ATOMIC_ACQUIRE);
	uint32_t flushed = __atomic_load_n(&g_mali.flushed_fence, __ATOMIC_ACQUIRE);
	if (done != 0u && flushed != 0u &&
	    mali_g710_fence_seq_done(done, fence) &&
	    mali_g710_fence_seq_done(flushed, fence)) {
		return true;
	}
	if (__atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) == 0u) {
		return false;
	}

	/* Flush GPU L2/LSC to DRAM before declaring `fence` complete for CPU/display readers. */
	nami_kpi_mtx_lock(g_mali.gpu_lock);
	done = mali_poll_completed_locked(true);
	flushed = __atomic_load_n(&g_mali.flushed_fence, __ATOMIC_ACQUIRE);
	nami_kpi_mtx_unlock(g_mali.gpu_lock);
	return done != 0u && flushed != 0u &&
	    mali_g710_fence_seq_done(done, fence) &&
	    mali_g710_fence_seq_done(flushed, fence);
}

static int
mali_wait_fence_ns(uint32_t fence, uint64_t timeout_ns)
{
	if (mali_fence_done(fence)) {
		return 0;
	}
	if (timeout_ns == 0ULL) {
		return ETIMEDOUT;
	}

	uint64_t dt = 0ULL;
	nanoseconds_to_absolutetime(timeout_ns, &dt);
	uint64_t deadline = mach_absolute_time() + dt;

	for (;;) {
		uint64_t irq_snap = __atomic_load_n(&g_mali.irqs_job, __ATOMIC_ACQUIRE);
		if (mali_fence_done(fence)) {
			return 0;
		}
		uint64_t now = mach_absolute_time();
		if (now >= deadline) {
			return ETIMEDOUT;
		}

		uint64_t slice = 0ULL;
		clock_interval_to_deadline(2u, NSEC_PER_MSEC, &slice);
		if (slice > deadline) {
			slice = deadline;
		}
		(void)assert_wait_deadline((event_t)&g_mali.fence_chan, THREAD_UNINT, slice);
		if (__atomic_load_n(&g_mali.irqs_job, __ATOMIC_ACQUIRE) != irq_snap) {
			(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ==========================================================================
 * Command Stream Submission (`submit_v2`) onto CSG0 Queue 0
 * ========================================================================== */

static uint32_t
mali_submit_v2(const uint64_t *iova, const uint32_t *dwords, unsigned n,
    __unused uint32_t flags, bool *busy)
{
	if (busy != NULL) {
		*busy = false;
	}
	if (iova == NULL || dwords == NULL || n == 0u || n > MALI_IB_MAX) {
		return 0u;
	}
	if (!mali_ensure_ready(5000u)) {
		return 0u;
	}

	/* Validate 8-byte aligned CSF command buffers before acquiring gpu_lock. */
	for (unsigned i = 0u; i < n; i++) {
		if (dwords[i] == 0u || dwords[i] > 0x0FFFFFu || (dwords[i] & 1u) != 0u ||
		    (iova[i] & 7ULL) != 0ULL) {
			return 0u;
		}
	}

	nami_kpi_mtx_lock(g_mali.gpu_lock);

	if (__atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) == 0u ||
	    g_mali.ring_kva == 0u || g_mali.user_in == NULL || g_mali.user_out == NULL) {
		nami_kpi_mtx_unlock(g_mali.gpu_lock);
		return 0u;
	}

	/* Flush deferred AS1 page-table updates once before queueing work. */
	nami_kpi_mtx_lock(g_mali.mmu_lock);
	bool need_as1_flush = g_mali.as1_flush_pending;
	g_mali.as1_flush_pending = false;
	nami_kpi_mtx_unlock(g_mali.mmu_lock);
	if (need_as1_flush) {
		mali_mmu_as_program(1u, g_mali.as1_root_pa);
	}

	/* Build CSF ringbuffer packet: CALL each stream, WAIT all 8 scoreboards, SYNC_ADD64 seqno. */
	uint64_t cmd[MALI_IB_MAX * 3u + 16u];
	uint32_t cnt = 0u;
	for (unsigned i = 0u; i < n; i++) {
		uint32_t sz = dwords[i] * 4u;
		cmd[cnt++] = mali_csf_move48(92u, iova[i]);
		cmd[cnt++] = mali_csf_move32(94u, sz);
		cmd[cnt++] = mali_csf_call(92u, 94u);
	}
	cmd[cnt++] = mali_csf_wait(0xFFu);

	/*
	 * Monotonic Ring-0 30-bit fence (1 .. 0x3FFFFFFF, never 0).
	 * On the rare wrap where (submitted_seq + 1) & 0x3FFFFFFF == 0, add 2 so fence
	 * stays strictly non-zero and *seqno_ptr & 0x3FFFFFFF always equals the fence.
	 */
	uint64_t inc = 1ULL;
	if (((g_mali.submitted_seq + 1ULL) & MALI_FENCE_SEQ_MASK) == 0ULL) {
		inc = 2ULL;
	}
	uint64_t next_seq = g_mali.submitted_seq + inc;
	uint32_t fence = (uint32_t)(next_seq & MALI_FENCE_SEQ_MASK);

	cmd[cnt++] = mali_csf_move48(92u, g_mali.seqno_va);
	cmd[cnt++] = mali_csf_move48(94u, inc);
	cmd[cnt++] = mali_csf_sync_add64_csg(92u, 94u);
	cmd[cnt++] = mali_csf_nop();
	while (((g_mali.ring_insert + (uint64_t)cnt * 8ULL) & 63ULL) != 0ULL) {
		cmd[cnt++] = mali_csf_nop();
	}

	uint64_t bytes = (uint64_t)cnt * 8ULL;

	/* Verify ringbuffer has room relative to hardware extract pointer. */
	mali_from_gpu(g_mali.user_out, 16u);
	uint64_t extract = *(volatile uint64_t *)g_mali.user_out;
	if (g_mali.ring_insert + bytes - extract > MALI_RING_SIZE) {
		mali_flush_gpu();
		mali_from_gpu(g_mali.user_out, 16u);
		extract = *(volatile uint64_t *)g_mali.user_out;
		if (g_mali.ring_insert + bytes - extract > MALI_RING_SIZE) {
			nami_kpi_mtx_unlock(g_mali.gpu_lock);
			if (busy != NULL) {
				*busy = true;
			}
			return 0u;
		}
	}

	/* Write instructions into circular ringbuffer and clean written lines to PoC. */
	uint64_t ring_mask = (uint64_t)MALI_RING_SIZE - 1ULL;
	for (uint32_t i = 0u; i < cnt; i++) {
		uint64_t off = (g_mali.ring_insert + (uint64_t)i * 8ULL) & ring_mask;
		*(uint64_t *)(g_mali.ring_kva + (vm_offset_t)off) = cmd[i];
	}
	uint64_t at = g_mali.ring_insert & ring_mask;
	if (at + bytes <= MALI_RING_SIZE) {
		mali_to_gpu((void *)(g_mali.ring_kva + (vm_offset_t)at), (size_t)bytes);
	} else {
		uint64_t first = MALI_RING_SIZE - at;
		mali_to_gpu((void *)(g_mali.ring_kva + (vm_offset_t)at), (size_t)first);
		mali_to_gpu((void *)g_mali.ring_kva, (size_t)(bytes - first));
	}

	g_mali.ring_insert += bytes;
	g_mali.submitted_seq = next_seq;
	__atomic_store_n(&g_mali.last_submitted_fence, fence, __ATOMIC_RELEASE);
	{
		int pid = proc_selfpid();
		if (pid > 0) {
			bool updated = false;
			for (uint32_t pi = 0u; pi < MALI_PID_FENCE_SLOTS; pi++) {
				if (g_mali.pid_fences[pi].pid == pid) {
					g_mali.pid_fences[pi].fence = fence;
					updated = true;
					break;
				}
			}
			if (!updated) {
				uint32_t slot = g_mali.pid_fence_next++ % MALI_PID_FENCE_SLOTS;
				g_mali.pid_fences[slot].pid   = pid;
				g_mali.pid_fences[slot].fence = fence;
			}
		}
	}
	__atomic_fetch_add(&g_mali.submits_total, 1ULL, __ATOMIC_RELAXED);

	*(volatile uint64_t *)g_mali.user_in = g_mali.ring_insert;
	mali_to_gpu(g_mali.user_in, 16u);

	/* Flush GPU L2/LSC/CS fetch caches, re-request endpoints if CSG0 idled, ring doorbells. */
	mali_flush_gpu();
	mali_from_gpu(g_mali.csg_out, 64u);
	uint32_t csg_req = g_mali.csg_in[MALI_CSG_REQ / 4u];
	uint32_t csg_ack = g_mali.csg_out[MALI_CSG_ACK / 4u];
	bool was_idle = g_mali.csg_idle || (((csg_req ^ csg_ack) & MALI_CSG_REQ_IDLE) != 0u);
	g_mali.csg_idle = false;
	csg_req = (csg_req & ~MALI_CSG_REQ_IDLE) | (csg_ack & MALI_CSG_REQ_IDLE);
	if (was_idle) {
		csg_req = (csg_req & ~MALI_CSG_REQ_EP_CFG) | ((csg_ack ^ MALI_CSG_REQ_EP_CFG) & MALI_CSG_REQ_EP_CFG);
	}
	g_mali.csg_in[MALI_CSG_REQ / 4u]     = csg_req;
	g_mali.csg_in[MALI_CSG_IRQ_ACK / 4u] = g_mali.csg_out[MALI_CSG_IRQ_REQ / 4u];
	g_mali.csg_in[MALI_CSG_DB_REQ / 4u]  = (g_mali.csg_in[MALI_CSG_DB_REQ / 4u] & ~1u) |
	    ((g_mali.csg_out[MALI_CSG_DB_ACK / 4u] ^ 1u) & 1u);
	mali_to_gpu(g_mali.csg_in, 64u);

	if (!g_mali.job_irq_attached) {
		mali_wr32(MALI_REG_JOB_IRQ_CLEAR, 0xFFFFFFFFu);
	}

	mali_from_gpu(g_mali.glb_out, 64u);
	g_mali.glb_in[MALI_GLB_DB_REQ / 4u] = (g_mali.glb_in[MALI_GLB_DB_REQ / 4u] & ~1u) |
	    ((g_mali.glb_out[MALI_GLB_DB_ACK / 4u] ^ 1u) & 1u);
	mali_to_gpu(g_mali.glb_in, 64u);

	mali_ring_doorbell(0u);
	mali_ring_doorbell(MALI_USER_DOORBELL);

	nami_kpi_mtx_unlock(g_mali.gpu_lock);
	mali_dvfs_note_submit();
	return fence;
}

/* ==========================================================================
 * Cross-Process NamiSharedEvent Fence-Completion Queue
 * ========================================================================== */

static void
mali_event_drain_done(void)
{
	if (__atomic_load_n(&g_mali.event_active_count, __ATOMIC_ACQUIRE) == 0u ||
	    g_mali.event_lock == NULL) {
		return;
	}

	/* Refresh hardware completion state under gpu_lock BEFORE acquiring event_lock (zero lock nesting). */
	if (__atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) != 0u && g_mali.gpu_lock != NULL) {
		nami_kpi_mtx_lock(g_mali.gpu_lock);
		(void)mali_poll_completed_locked(true);
		nami_kpi_mtx_unlock(g_mali.gpu_lock);
	}

	uint32_t done = __atomic_load_n(&g_mali.completed_fence, __ATOMIC_ACQUIRE);

	for (;;) {
		void *ev = NULL;
		uint64_t val = 0ULL;

		nami_kpi_mtx_lock(g_mali.event_lock);
		for (uint32_t i = 0u; i < MALI_EVENT_SIG_MAX; i++) {
			if (!g_mali.event_sigs[i].active) {
				continue;
			}
			uint32_t f = g_mali.event_sigs[i].fence;
			if ((f & MALI_FENCE_SEQ_MASK) == 0u ||
			    (done != 0u && mali_g710_fence_seq_done(done, f))) {
				ev  = g_mali.event_sigs[i].ev;
				val = g_mali.event_sigs[i].value;
				g_mali.event_sigs[i].ev     = NULL;
				g_mali.event_sigs[i].active = false;
				__atomic_fetch_sub(&g_mali.event_active_count, 1u, __ATOMIC_RELEASE);
				break;
			}
		}
		nami_kpi_mtx_unlock(g_mali.event_lock);

		if (ev == NULL) {
			break;
		}
		nami_shared_event_signal(ev, val);
		nami_shared_event_release(ev);
	}
}

static void
mali_event_worker(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		mali_event_drain_done();
		uint32_t active = __atomic_load_n(&g_mali.event_active_count, __ATOMIC_ACQUIRE);
		if (active == 0u) {
			(void)assert_wait((event_t)&g_mali.event_chan, THREAD_UNINT);
			if (__atomic_load_n(&g_mali.event_active_count, __ATOMIC_ACQUIRE) != 0u) {
				(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
				continue;
			}
			(void)thread_block(THREAD_CONTINUE_NULL);
		} else {
			uint64_t dl = 0ULL;
			clock_interval_to_deadline(2u, NSEC_PER_MSEC, &dl);
			(void)assert_wait_deadline((event_t)&g_mali.event_chan, THREAD_UNINT, dl);
			(void)thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

static void
mali_event_ensure_worker(void)
{
	bool need_start = false;
	nami_kpi_mtx_lock(g_mali.event_lock);
	if (!g_mali.event_thread_up) {
		g_mali.event_thread_up = true;
		need_start = true;
	}
	nami_kpi_mtx_unlock(g_mali.event_lock);

	if (need_start) {
		thread_t th = THREAD_NULL;
		if (kernel_thread_start(mali_event_worker, NULL, &th) == KERN_SUCCESS && th != THREAD_NULL) {
			thread_deallocate(th);
		} else {
			nami_kpi_mtx_lock(g_mali.event_lock);
			g_mali.event_thread_up = false;
			nami_kpi_mtx_unlock(g_mali.event_lock);
		}
	}
}

static void
mali_event_signal_on_fence(void *ev, uint64_t value, uint32_t fence)
{
	if (ev == NULL) {
		return;
	}
	if (fence == 0u || mali_fence_done(fence)) {
		nami_shared_event_signal(ev, value);
		nami_shared_event_release(ev);
		return;
	}
	mali_event_ensure_worker();

	bool stored = false;
	bool was_empty = false;
	nami_kpi_mtx_lock(g_mali.event_lock);
	for (uint32_t i = 0u; i < MALI_EVENT_SIG_MAX; i++) {
		if (!g_mali.event_sigs[i].active) {
			g_mali.event_sigs[i].ev     = ev;
			g_mali.event_sigs[i].value  = value;
			g_mali.event_sigs[i].fence  = fence;
			g_mali.event_sigs[i].active = true;
			was_empty = (__atomic_fetch_add(&g_mali.event_active_count, 1u, __ATOMIC_RELEASE) == 0u);
			stored = true;
			break;
		}
	}
	nami_kpi_mtx_unlock(g_mali.event_lock);

	if (!stored) {
		(void)mali_wait_fence_ns(fence, 2000000000ULL);
		nami_shared_event_signal(ev, value);
		nami_shared_event_release(ev);
		return;
	}
	if (was_empty || mali_fence_done(fence)) {
		thread_wakeup((event_t)&g_mali.event_chan);
	}
}

/* ==========================================================================
 * Core GPU Ops Tables (`nami_gpu_pm_ops`, `nami_gpu_surface_ops`, `nami_gpu_accel_ops`)
 * ========================================================================== */

static int
mali_g710_level_cap(unsigned max_lvl)
{
	__atomic_store_n(&g_mali.thermal_level_cap, (uint32_t)max_lvl, __ATOMIC_RELEASE);
	mali_dvfs_thermal_cap_changed((uint32_t)max_lvl);
	return 0;
}

static unsigned
mali_submit_ring(void)
{
	return 0u;
}

static unsigned
mali_submit_ring_for(__unused uint32_t submit_flags)
{
	return 0u;
}

static bool
mali_check_throttled(__unused int pid, __unused unsigned ring)
{
	return false;
}

static unsigned
mali_ibmax(void)
{
	return MALI_IB_MAX;
}

static bool
mali_lost(uint64_t *epoch, __unused uint32_t last_fence)
{
	uint64_t cur = __atomic_load_n(&g_mali.recoveries_total, __ATOMIC_ACQUIRE);
	if (epoch == NULL) {
		return false;
	}
	if (*epoch != cur) {
		*epoch = cur;
		return true;
	}
	return false;
}

static bool
mali_lost_spare(uint64_t *epoch, uint32_t last_fence, __unused int self_pid, __unused uint32_t *spared)
{
	return mali_lost(epoch, last_fence);
}

static uint64_t
mali_recoveries(void)
{
	return __atomic_load_n(&g_mali.recoveries_total, __ATOMIC_ACQUIRE);
}

static uint64_t
mali_suspends(void)
{
	return __atomic_load_n(&g_mali.suspends_total, __ATOMIC_ACQUIRE);
}

static uint64_t
mali_timestamp(void)
{
	if (g_mali.gpu_va != 0u && __atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) != 0u) {
		return mali_rd64(MALI_REG_TIMESTAMP_LO);
	}
	return mach_absolute_time();
}

static bool
mali_get_device_info(struct nami_gpu_device_info *out)
{
	if (out == NULL || g_mali.probe.state != MALI_G710_STATE_PROBED) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->chip_id            = g_mali.probe.gpu_id;
	out->gmem_bytes         = (g_mali.probe.l2.total_size_bytes <= 0xFFFFFFFFULL)
	    ? (uint32_t)g_mali.probe.l2.total_size_bytes : 0u;
	out->device_flags       = 1u; /* NativeAdrenoDeviceClientIova */
	/* Linear-only until ExynosDisplayDECON and NamiMetalMali implement AFBC scanout. */
	out->surface_mod        = 0u;
	out->surface_mod_fourcc = 0u;
	return true;
}

static uint32_t
mali_scanout_last_fence(int pid)
{
	if (pid < 0) {
		return __atomic_load_n(&g_mali.last_submitted_fence, __ATOMIC_ACQUIRE);
	}
	uint32_t f = 0u;
	if (g_mali.gpu_lock != NULL) {
		nami_kpi_mtx_lock(g_mali.gpu_lock);
		for (uint32_t i = 0u; i < MALI_PID_FENCE_SLOTS; i++) {
			if (g_mali.pid_fences[i].pid == pid) {
				f = g_mali.pid_fences[i].fence;
				break;
			}
		}
		nami_kpi_mtx_unlock(g_mali.gpu_lock);
	}
	return f;
}

static int
mali_scanout_wait_fence_soft(uint32_t fence, unsigned ms)
{
	if (fence == 0u || __atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE) == 0u) {
		return 0;
	}
	return (mali_wait_fence_ns(fence, (uint64_t)ms * 1000000ULL) == 0) ? 0 : -1;
}

static const struct nami_gpu_pm_ops g_mali_pm_ops = {
	NAMI_OPS_INIT(NAMI_GPU_PM_OPS_ABI_VERSION, struct nami_gpu_pm_ops),
	.dcvs_boost = mali_dvfs_boost,
	.level_cap  = mali_g710_level_cap,
	.pool_free  = mali_pool_free,
};

static const struct nami_gpu_surface_ops g_mali_surface_ops = {
	NAMI_OPS_INIT(NAMI_GPU_SURFACE_OPS_ABI_VERSION, struct nami_gpu_surface_ops),
	.fence_done    = mali_fence_done,
	.wait_fence_ns = mali_wait_fence_ns,
	.submit_ring   = mali_submit_ring,
	.pool_alloc    = mali_pool_alloc,
};

/*
 * Minimal scanout ops for AppleCLCD::presentCPU() (NamiFramebuffer.cpp):
 * `.ready = NULL` keeps GPU-composited presentGPU off while `.last_fence` and
 * `.wait_fence_soft` ensure presentCPU() waits for in-flight Mali rendering
 * before flushing CPU caches and copying surfaces to the DECON framebuffer.
 */
static const struct nami_gpu_scanout_ops g_mali_scanout_ops = {
	NAMI_OPS_INIT(NAMI_GPU_SCANOUT_OPS_ABI_VERSION, struct nami_gpu_scanout_ops),
	.ready           = NULL,
	.last_fence      = mali_scanout_last_fence,
	.wait_fence_soft = mali_scanout_wait_fence_soft,
};

static const struct nami_gpu_accel_ops g_mali_accel_ops = {
	NAMI_OPS_INIT(NAMI_GPU_ACCEL_OPS_ABI_VERSION, struct nami_gpu_accel_ops),
	.window_alloc           = mali_window_alloc,
	.window_free            = mali_window_free,
	.map_at_prot            = mali_map_at_prot,
	.unmap_at               = mali_unmap_at,
	.submit_v2              = mali_submit_v2,
	.submit_ring_for        = mali_submit_ring_for,
	.check_throttled        = mali_check_throttled,
	.ibmax                  = mali_ibmax,
	.event_signal_on_fence  = mali_event_signal_on_fence,
	.event_drain_done       = mali_event_drain_done,
	.lost                   = mali_lost,
	.lost_spare             = mali_lost_spare,
	.recoveries             = mali_recoveries,
	.suspends               = mali_suspends,
	.timestamp              = mali_timestamp,
	.pool_alloc_owned_quiet = mali_pool_alloc_owned_quiet,
	.pool_alloc_sg          = mali_pool_alloc_sg,
	.pool_free_sg           = mali_pool_free_sg,
	.pool_avail             = mali_pool_avail,
	.pool_largest           = mali_pool_largest,
	.pool_limits            = mali_pool_limits,
	.pool_flags             = mali_pool_flags,
	.get_device_info        = mali_get_device_info,
};

static void
mali_g710_publish_caps(const struct mali_g710_hw_probe *p)
{
	struct nami_gpu_caps caps;
	memset(&caps, 0, sizeof(caps));
	NAMI_ABI_SET(&caps, NAMI_GPU_CAPS_ABI_VERSION);

	caps.valid   = 1u;
	caps.chip_id = p->gpu_id;

	const char *prod = mali_g710_product_name(&p->id);
	if (p->shader_core_count > 0u) {
		snprintf(caps.gpu_name, sizeof(caps.gpu_name), "ARM %s MC%u",
		    prod, p->shader_core_count);
	} else {
		snprintf(caps.gpu_name, sizeof(caps.gpu_name), "ARM %s", prod);
	}

	uint32_t max_wg = p->thread.max_workgroup_size;
	if (max_wg == 0u || max_wg > 2048u) {
		max_wg = 1024u;
	}
	caps.max_threads_per_threadgroup  = max_wg;
	caps.max_threadgroup_memory       = 32768u;
	caps.min_linear_texture_alignment = 64u;
	/* Valhall v10 has 1x and 4x MSAA only (no 2x sample pattern). */
	caps.sample_count_mask            = MALI_G710_SAMPLE_COUNT_MASK;
	caps.max_buffer_length            = 256ULL << 20;
	/*
	 * Omit NAMI_GPU_CAP_XR10 (NamiMetalMali does not yet support XR10 formats
	 * 550..555) and NAMI_GPU_CAP_AFBC / surface_mod (linear-only while
	 * ExynosDisplayDECON and c_api_mali.cpp do not yet implement AFBC).
	 */
	caps.hw_feature_flags             = NAMI_GPU_CAP_ASTC |
	    NAMI_GPU_CAP_NONUNIFORM_TG | NAMI_GPU_CAP_3D;
	caps.gmem_bytes                   = (p->l2.total_size_bytes <= 0xFFFFFFFFULL)
	    ? (uint32_t)p->l2.total_size_bytes : 0u;
	caps.max_viewport_count           = 16u;
	caps.surface_mod                  = 0u;
	caps.surface_mod_fourcc           = 0u;

	(void)nami_gpu_caps_register(&caps);
}

/* ==========================================================================
 * Dynamic Portable Sysctl: `nami.gpu.mali_info`
 * ========================================================================== */

static int
sysctl_mali_g710_info(__unused struct sysctl_oid *oidp, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	char buf[1024];
	const struct mali_g710_fdt_info *f = &g_mali.fdt;
	const struct mali_g710_hw_probe *p = &g_mali.probe;
	uint32_t cap = __atomic_load_n(&g_mali.thermal_level_cap, __ATOMIC_RELAXED);
	uint32_t fw_ok = __atomic_load_n(&g_mali.fw_ready, __ATOMIC_ACQUIRE);
	uint32_t mcu_ok = __atomic_load_n(&g_mali.mcu_ready, __ATOMIC_ACQUIRE);
	uint64_t subs = __atomic_load_n(&g_mali.submits_total, __ATOMIC_RELAXED);
	uint32_t fdone = __atomic_load_n(&g_mali.completed_fence, __ATOMIC_ACQUIRE);
	uint64_t irqs = __atomic_load_n(&g_mali.irqs_job, __ATOMIC_RELAXED) +
	    __atomic_load_n(&g_mali.irqs_mmu, __ATOMIC_RELAXED) +
	    __atomic_load_n(&g_mali.irqs_gpu, __ATOMIC_RELAXED);
	uint64_t faults = __atomic_load_n(&g_mali.faults_total, __ATOMIC_RELAXED);
	uint64_t pool_used_mb = 0ULL, pool_cap_mb = 0ULL;
	mali_pool_usage_mb(&pool_used_mb, &pool_cap_mb);
	int len;

	if (p->state == MALI_G710_STATE_PROBED) {
		uint32_t gpu_stat = (g_mali.gpu_va != 0u) ? mali_rd32(MALI_REG_GPU_STATUS) : p->gpu_status;
		uint32_t mcu_stat = (g_mali.gpu_va != 0u) ? mali_rd32(MALI_REG_MCU_STATUS) : p->mcu_status;
		len = snprintf(buf, sizeof(buf),
		    "state=%s prod=%s gpu_id=0x%08x arch=%u.%u.%u r%up%u csf_id=0x%08x "
		    "l2_features=0x%08x core_features=0x%08x tiler_features=0x%08x "
		    "mem_features=0x%08x mmu_features=0x%08x as_present=0x%08x "
		    "thread_features=0x%08x max_threads=%u max_wg=%u max_barrier=%u "
		    "coherency_features=0x%08x "
		    "cores=%u shader_present=0x%llx tiler_present=0x%llx l2_present=0x%llx "
		    "l2_kb=%llu(%ux%u) va=%u pa=%u as=%u "
		    "pd_g3d=0x%x pd_emb=0x%x irq=%u/%u/%u "
		    "gpu_stat=0x%x mcu_stat=0x%x fw_ready=%u mcu_ready=%u "
		    "heap_ctx=0x%llx heap_first=0x%llx heap_desc=0x%llx "
		    "submits=%llu fence_done=%u irqs=%llu faults=%llu "
		    "pool_mb=%llu/%llu freq=%u/%ukhz tcap=%u",
		    mali_g710_state_name(p->state),
		    mali_g710_product_name(&p->id),
		    p->gpu_id,
		    p->id.arch_major, p->id.arch_minor, p->id.arch_rev,
		    p->id.version_major, p->id.version_minor,
		    p->csf_id,
		    p->l2_features, p->core_features, p->tiler_features,
		    p->mem_features, p->mmu_features, p->as_present,
		    p->thread_features, p->thread_max_threads, p->thread_max_workgroup, p->thread_max_barrier,
		    p->coherency_features,
		    p->shader_core_count,
		    (unsigned long long)p->shader_present,
		    (unsigned long long)p->tiler_present,
		    (unsigned long long)p->l2_present,
		    (unsigned long long)(p->l2.total_size_bytes >> 10),
		    p->l2.slice_count,
		    p->l2.slice_size_bytes >> 10,
		    p->mmu.va_bits, p->mmu.pa_bits, p->mmu.as_count,
		    p->pd_g3d_status, p->pd_emb_status,
		    f->irq_job, f->irq_mmu, f->irq_gpu,
		    gpu_stat, mcu_stat, fw_ok, mcu_ok,
		    (unsigned long long)g_mali.heap_ctx_va,
		    (unsigned long long)g_mali.heap_first_va,
		    (unsigned long long)g_mali.heap_desc_va,
		    (unsigned long long)subs, fdone,
		    (unsigned long long)irqs, (unsigned long long)faults,
		    (unsigned long long)pool_used_mb, (unsigned long long)pool_cap_mb,
		    mali_dvfs_cur_g3d_khz(), mali_dvfs_cur_g3dl2_khz(), cap);
	} else {
		len = snprintf(buf, sizeof(buf),
		    "state=%s gpu_pa=0x%llx pd_g3d=0x%x(on=%u) pd_emb=0x%x(on=%u) "
		    "gpu_id=0x%08x irq=%u/%u/%u fw_ready=%u mcu_ready=%u "
		    "submits=%llu fence_done=%u irqs=%llu faults=%llu tcap=%u",
		    mali_g710_state_name(p->state),
		    (unsigned long long)f->gpu_pa,
		    p->pd_g3d_status, p->pd_g3d_on ? 1u : 0u,
		    p->pd_emb_status, p->pd_emb_on ? 1u : 0u,
		    p->gpu_id,
		    f->irq_job, f->irq_mmu, f->irq_gpu,
		    fw_ok, mcu_ok, (unsigned long long)subs, fdone,
		    (unsigned long long)irqs, (unsigned long long)faults, cap);
	}

	if (len < 0) {
		buf[0] = '\0';
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

/* ==========================================================================
 * Phased Startup Entry (NAMI_PHASE_GRAPHICS)
 * ========================================================================== */

static void
mali_decline_all(const char *why)
{
	nami_iface_decline("nami_gpu_caps", why);
	nami_iface_decline("nami_gpu_pm_ops", why);
	nami_iface_decline("nami_gpu_surface_ops", why);
	nami_iface_decline("nami_gpu_scanout_ops", why);
	nami_iface_decline("nami_gpu_accel_ops", why);
}

static void
mali_g710_startup(void)
{
	uint32_t on = 1u;
	(void)PE_parse_boot_argn("namimali", &on, sizeof(on));
	if (on == 0u) {
		g_mali.probe.state = MALI_G710_STATE_DISABLED;
		printf("NAMI MALI-G710: disabled by boot-arg (namimali=0)\n");
		mali_decline_all("boot-arg-disabled");
		return;
	}

	printf("NAMI MALI-G710: startup begin (phase late)\n");
	if (!mali_g710_discover_fdt(&g_mali.fdt)) {
		g_mali.probe.state = MALI_G710_STATE_ABSENT;
		printf("NAMI MALI-G710: absent in FDT, declining\n");
		mali_decline_all("no-mali-node");
		return;
	}

	/*
	 * CRITICAL AXI SAFETY: Map and check BOTH Exynos G3D power domains
	 * (`pd-g3d` +0x04 and `pd-embedded_g3d` +0x04) BEFORE mapping or reading
	 * ANY GPU MMIO register (`gpu_pa`).
	 */
	if (g_mali.fdt.has_pd_g3d) {
		uint64_t page_pa = g_mali.fdt.pd_g3d_pa & ~((uint64_t)MALI_GPU_CTRL_PAGE_SIZE - 1u);
		g_mali.pd_g3d_page_off = (uint32_t)(g_mali.fdt.pd_g3d_pa - page_pa);
		g_mali.pd_g3d_page_va  = nami_kpi_io_map(page_pa, MALI_GPU_CTRL_PAGE_SIZE,
		    NAMI_IO_MAP_DEVICE);
		if (g_mali.pd_g3d_page_va == 0u) {
			g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
			mali_unmap_pd_windows(&g_mali);
			printf("NAMI MALI-G710: failed to map pd-g3d (0x%llx), declining\n",
			    (unsigned long long)g_mali.fdt.pd_g3d_pa);
			mali_decline_all("pd-map-failed");
			goto register_sysctl;
		}
	}

	if (g_mali.fdt.has_pd_emb_g3d) {
		uint64_t page_pa = g_mali.fdt.pd_emb_g3d_pa & ~((uint64_t)MALI_GPU_CTRL_PAGE_SIZE - 1u);
		g_mali.pd_emb_page_off = (uint32_t)(g_mali.fdt.pd_emb_g3d_pa - page_pa);
		g_mali.pd_emb_page_va  = nami_kpi_io_map(page_pa, MALI_GPU_CTRL_PAGE_SIZE,
		    NAMI_IO_MAP_DEVICE);
		if (g_mali.pd_emb_page_va == 0u) {
			g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
			mali_unmap_pd_windows(&g_mali);
			printf("NAMI MALI-G710: failed to map pd-embedded_g3d (0x%llx), declining\n",
			    (unsigned long long)g_mali.fdt.pd_emb_g3d_pa);
			mali_decline_all("pd-map-failed");
			goto register_sysctl;
		}
	}

	if (!mali_g710_check_power_domains(&g_mali_io_ops, &g_mali, &g_mali.fdt, &g_mali.probe)) {
		mali_unmap_pd_windows(&g_mali);
		printf("NAMI MALI-G710: G3D power domain off (g3d=0x%x emb=0x%x), declining\n",
		    g_mali.probe.pd_g3d_status, g_mali.probe.pd_emb_status);
		mali_decline_all("g3d-pd-off");
		goto register_sysctl;
	}
	mali_unmap_pd_windows(&g_mali);

	/* Power domains verified ON: map GPU control/JOB/MMU/AS (64 KiB) + Doorbells 0..1 (128 KiB). */
	g_mali.gpu_va = nami_kpi_io_map(g_mali.fdt.gpu_pa, MALI_GPU_MMIO_SIZE, NAMI_IO_MAP_DEVICE);
	if (g_mali.gpu_va == 0u) {
		g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
		printf("NAMI MALI-G710: failed to map GPU MMIO (0x%llx)\n",
		    (unsigned long long)g_mali.fdt.gpu_pa);
		mali_decline_all("gpu-map-failed");
		goto register_sysctl;
	}

	if (!mali_g710_probe_gpu_regs(&g_mali_io_ops, &g_mali, &g_mali.probe)) {
		mali_unmap_gpu_windows(&g_mali);
		printf("NAMI MALI-G710: invalid GPU_ID=0x%08x (pd g3d=0x%x emb=0x%x), declining\n",
		    g_mali.probe.gpu_id, g_mali.probe.pd_g3d_status, g_mali.probe.pd_emb_status);
		mali_decline_all("bad-gpu-id");
		goto register_sysctl;
	}

	if (g_mali.fdt.gpu_size >= MALI_GPU_DOORBELL_OFF + MALI_GPU_DOORBELL_MAP_SIZE) {
		g_mali.doorbell_va = nami_kpi_io_map(g_mali.fdt.gpu_pa + MALI_GPU_DOORBELL_OFF,
		    MALI_GPU_DOORBELL_MAP_SIZE, NAMI_IO_MAP_DEVICE);
	}
	if (g_mali.doorbell_va == 0u) {
		mali_unmap_gpu_windows(&g_mali);
		g_mali.probe.state = MALI_G710_STATE_MAP_FAILED;
		printf("NAMI MALI-G710: failed to map GPU doorbells (0x%llx)\n",
		    (unsigned long long)(g_mali.fdt.gpu_pa + MALI_GPU_DOORBELL_OFF));
		mali_decline_all("doorbell-map-failed");
		goto register_sysctl;
	}

	g_mali.gpu_lock   = nami_kpi_mtx_alloc("mali_g710_gpu");
	g_mali.mmu_lock   = nami_kpi_mtx_alloc("mali_g710_mmu");
	g_mali.event_lock = nami_kpi_mtx_alloc("mali_g710_event");
	if (g_mali.gpu_lock == NULL || g_mali.mmu_lock == NULL || g_mali.event_lock == NULL ||
	    mali_pool_init() != 0 || mali_mmu_init() != 0) {
		mali_unmap_gpu_windows(&g_mali);
		printf("NAMI MALI-G710: failed to initialize locks/pool/MMU\n");
		mali_decline_all("init-oom");
		goto register_sysctl;
	}

	const struct mali_g710_hw_probe *p = &g_mali.probe;
	printf("NAMI MALI-G710: GPU_ID=0x%08x (%s arch=%u.%u.%u prod=0x%04x r%up%u) "
	    "cores=%u (shader=0x%llx tiler=0x%llx l2=0x%llx) L2=%lluKB(%ux%uKB) "
	    "MMU=%uVA/%uPA AS=%u(0x%x) CSF_ID=0x%08x(mcu=%u.%u.%u csh=%u.%u.%u) "
	    "pd=0x%x/0x%x irq=%u/%u/%u\n",
	    p->gpu_id, mali_g710_product_name(&p->id),
	    p->id.arch_major, p->id.arch_minor, p->id.arch_rev, p->id.product_id,
	    p->id.version_major, p->id.version_minor,
	    p->shader_core_count,
	    (unsigned long long)p->shader_present,
	    (unsigned long long)p->tiler_present,
	    (unsigned long long)p->l2_present,
	    (unsigned long long)(p->l2.total_size_bytes >> 10),
	    p->l2.slice_count, p->l2.slice_size_bytes >> 10,
	    p->mmu.va_bits, p->mmu.pa_bits,
	    p->mmu.as_count, p->mmu.as_present,
	    p->csf_id,
	    p->csf.mcu_major, p->csf.mcu_minor, p->csf.mcu_rev,
	    p->csf.csh_major, p->csf.csh_minor, p->csf.csh_rev,
	    p->pd_g3d_status, p->pd_emb_status,
	    g_mali.fdt.irq_job, g_mali.fdt.irq_mmu, g_mali.fdt.irq_gpu);

	/*
	 * Register GPU ops tables immediately so NamiAccelerator and NamiSurface bind cleanly.
	 * Order: pm_ops (pool_free) before surface_ops (pool_alloc wakes pool waiters), then accel_ops.
	 * Launch deferred firmware loader thread to boot the MCU once rootfs mounts.
	 */
	mali_g710_publish_caps(p);
	(void)nami_gpu_pm_register(&g_mali_pm_ops);
	(void)nami_gpu_surface_register(&g_mali_surface_ops);
	(void)nami_gpu_scanout_register(&g_mali_scanout_ops);
	(void)nami_gpu_accel_register(&g_mali_accel_ops);
	mali_dvfs_init();
	(void)mali_fw_start_loader();
	printf("NAMI MALI-G710: ops registered & deferred loader started\n");

register_sysctl:
	g_mali.info_oid = nami_kpi_sysctl_add_proc("gpu", "mali_info", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_mali_g710_info,
	    "ARM Mali-G710 CSF GPU hardware features, firmware/MCU state, submits, fences & pool usage");
}

/*
 * Run at NAMI_PHASE_LATE + 1 (after ExynosUSB at NAMI_PHASE_COMMS so USB netlog/SSH
 * and remote-reboot are always live before GPU init, yet still before launchd starts
 * backboardd / userland Metal clients).
 */
NAMI_STARTUP_ENTRY(NAMI_PHASE_LATE + 1u, "mali-g710-csf", mali_g710_startup);

/*
 * Adreno 640 core shared by the kernel (bsd/dev/sweet_gpu.c) and the
 * userland bring-up tool (phone/gpu/gpu.c, built from this same file): power
 * and GMU boot, HFI, SMMU banks, SQE + CP + zap shader, ringbuffer
 * submission, 4K page mappings, and the 2D blit stream.
 *
 * The environment supplies the a6_* hooks below (physical register and
 * memory access, delays, logging, SMC, firmware).
 *
 * One 16 MB contiguous pool (2 MB aligned) holds the GPU's own memory:
 *
 *   pool + 0x000000  GMU page tables, icache/dcache windows, log, HFI
 *   pool + 0x0a0000  zap shader metadata for TrustZone
 *   pool + 0x100000  GPU page tables: L1, L2 (2 MB blocks), then an arena of 4K tables
 *   pool + 0x200000  SQE microcode
 *   pool + 0x210000  ringbuffer (32 KB)
 *   pool + 0x218000  scratch: fence (+0), tests (+0x100..), border colours (+0x800), event timestamps (+0x900)
 *   pool + 0x400000  free for the environment (userland: named buffers)
 *
 * GPU VA (39 bits): the pool at 0x10000000, the panel framebuffer at
 * 0x20000000, everything else (surfaces, replayed buffers) mapped with 4K
 * pages from 4 GB up.
 */
#ifndef SWEET_A6XX_H
#define SWEET_A6XX_H
#ifdef KERNEL
#include <sys/types.h>
#include <stdarg.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#endif

#define A6_POOL_SIZE		0x1000000ull
#define A6_POOL_ALIGN		0x200000ull
#define A6_OFF_ZAP_META		0x0a0000ull
#define A6_OFF_GT_L1		0x100000ull
#define A6_OFF_GT_L2		0x101000ull
#define A6_OFF_PT_ARENA		0x102000ull
#define A6_OFF_SQE		0x200000ull
#define A6_OFF_RING		0x210000ull
#define A6_OFF_SCRATCH		0x218000ull
#define A6_OFF_RING1		0x220000ull	/* GPU-13/GPU-54: Ring 1 (32 KB, high/foreground/SpringBoard) */
#define A6_OFF_RING2		0x228000ull	/* GPU-54: Ring 2 (32 KB, normal/app-default) */
#define A6_OFF_RING3		0x230000ull	/* GPU-54: Ring 3 (32 KB, background/poster/widget/low) */
#define A6_OFF_FREE		0x400000ull

#define A6_GVA_POOL		0x10000000ull
#define A6_GVA_SQE		0x12000000ull	/* GPU-13: 2 MB RO alias (AP=11) of A6_OFF_SQE so privileged ICACHE fetches pass SMMU */
#define A6_GVA_FB		0x20000000ull
#define A6_GVA_PREEMPT		0x30000000ull	/* GPU-13/GPU-54: 20 MB below 1 GB for Ring 0..3 preemption records */
#define A6_RING_SIZE		0x8000u
#define A6_RING_DW		(A6_RING_SIZE / 4)
#define A6_NRINGS		4u
#define A6_RING_MASK		3u

/* GPU-13/GPU-54: preemption record layout inside A6_GVA_PREEMPT (2 MB aligned, 10 x 2 MB L2 blocks = 20 MB for 4 rings) */
#define A6_PREEMPT_RING_STRIDE	0x00500000ull	/* 5 MB per ring: 4.25 MB priv rec + 256 KB non-priv */
#define A6_PREEMPT_POOL_SIZE	(A6_PREEMPT_RING_STRIDE * A6_NRINGS)	/* 20 MB total (4 rings x 5 MB stride) */
#define A6_PREEMPT_POOL_SIZE_2R	(A6_PREEMPT_RING_STRIDE * 2u)		/* 10 MB fallback (2 rings) */
#define A6_PREEMPT_REC_SIZE	0x00440000u	/* 4352 KB (>= A650 4192 KB) */
#define A6_PREEMPT_NP_OFF	0x00440000ull	/* non-priv save buffer offset within ring stride */
#define A6_PREEMPT_NP_SIZE	0x00040000u	/* 256 KB (>= A6xx 192 KB user record) */
#define A6_PREEMPT_RECORD_MAGIC	0xAE399D6Eu

/* GPU-13/GPU-54: scratch offsets inside A6_OFF_SCRATCH (32 KB: 0x218000..0x220000) */
#define A6_FENCE_OFF(r)		(4ull * ((r) & A6_RING_MASK))		/* +0x0000..+0x000c Ring 0..3 fences */
#define A6_RPTR_OFF(r)		(0x10ull + 4ull * ((r) & A6_RING_MASK))	/* +0x0010..+0x001c Ring 0..3 shadow rptrs */
#define A6_PREEMPT_CTR_OFF(r)	(0x6000ull + 0x40ull * ((r) & A6_RING_MASK)) /* +0x6000..+0x60ff Ring 0..3 (64 B each) */
#define A6_TS_OFF_R1		0x2000ull			/* +0x2000..0x2fff Ring 1 timestamp slots (256 x 16 B) */
#define A6_KMD_AMBLE_OFF	0x3400ull			/* +0x3400..0x37ff KMD_AMBLE post-reset restore IB */
#define A6_TS_OFF_R2		0x4000ull			/* +0x4000..0x4fff Ring 2 timestamp slots (256 x 16 B) */
#define A6_TS_OFF_R3		0x5000ull			/* +0x5000..0x5fff Ring 3 timestamp slots (256 x 16 B) */

/* GPU-54: encode 2-bit ring index in fence bits 30..31 and 30-bit seq (1..0x3ffffffe) in bits 0..29 */
#define A6_FENCE_RING_SHIFT	30u
#define A6_FENCE_RING_MASK	0xc0000000u
#define A6_FENCE_SEQ_MASK	0x3fffffffu
#define A6_FENCE_MAKE(r, seq)	((((uint32_t)(r) & A6_RING_MASK) << A6_FENCE_RING_SHIFT) | ((uint32_t)(seq) & A6_FENCE_SEQ_MASK))
#define A6_FENCE_RING(f)	(((uint32_t)(f) >> A6_FENCE_RING_SHIFT) & A6_RING_MASK)
#define A6_FENCE_SEQ(f)		((uint32_t)(f) & A6_FENCE_SEQ_MASK)
#define A6_FENCE_DIFF(a, b)	(((int32_t)(((uint32_t)(a) - (uint32_t)(b)) << 2)) >> 2)

#define A6_PREEMPT_NONE		0u
#define A6_PREEMPT_TRIGGERED	1u

extern uint64_t a6_pa_gpu, a6_pa_gpucc, a6_pa_smmu, a6_pa_fb;
extern uint64_t a6_fb_size, a6_fb_buf_off;
bool a6_board_addrs_init(void);
uint32_t a6_chip_id(void);
const char *a6_chip_name(void);
uint32_t a6_gmu_log_va(void);
void a6_bcm_names(const char **mc, const char **sh);
void a6_chip_info_str(char *buf, size_t len);

#define A6_FB_PA		a6_pa_fb
#define A6_FB_SIZE		a6_fb_size
#define A6_FB_BUF_OFF		a6_fb_buf_off

struct a6_ring_state {
	uint32_t wptr;			/* ring write pointer, dwords */
	uint32_t fence;			/* last 30-bit fence seq submitted (1..0x3ffffffe) */
	uint64_t submits;		/* total submits queued on this ring */
	uint64_t switches_to;		/* GPU-54: context switches into this ring (idle or preempt) */
	uint64_t preempts_to;		/* GPU-54: true busy preemptions into this ring */
};

struct a6_gpu {
	uint64_t pool_pa;
	uint64_t preempt_pa;		/* GPU-13/GPU-54: 2MB-aligned preemption pool PA (0 = unavailable) */
	uint64_t preempt_size;		/* GPU-54: mapped preemption pool size (20 MB for 4 rings, 10 MB for 2 rings) */
	uint32_t preempt_nrings;	/* GPU-54: hardware preemption rings backed by preempt_pa (0, 2, or 4) */
	int32_t gmu_smr, gmu_cb, gmu_smr4, gpu_smr, gpu_cb;
	uint32_t wptr;			/* ring 0 write pointer mirror, dwords */
	uint32_t fence;			/* ring 0 last fence value mirror */
	uint32_t hfi_seq;
	uint32_t pt_next;		/* next free table in the arena */
	uint64_t pt_free_head;		/* GPU-36: freelist of reclaimed 4K L3 page tables (PA; 0 = empty) */
	uint32_t pt_reclaimed;		/* GPU-36: count of reclaimed L3 page tables */
	uint32_t perf_level;		/* GMU perf vote: 1 (257 MHz) .. 5 (585 MHz); 0 = 1 */
	/* GPU-13/GPU-54: 4-ring priority & preemption state */
	struct a6_ring_state rb[A6_NRINGS];
	volatile uint32_t cur_ring;	/* active hardware ring (0=backboardd .. 3=background) */
	volatile uint32_t next_ring;	/* target ring while preempt_state == A6_PREEMPT_TRIGGERED */
	volatile uint32_t preempt_state; /* A6_PREEMPT_NONE | A6_PREEMPT_TRIGGERED */
	bool preempt_ready;		/* CP_SET_PSEUDO_REG succeeded and records mapped */
	bool preempt_dirty;		/* GPU-13: restore cluster regs once more on Ring 0 after mode -> 0 */
	uint32_t kmd_amble_dw;		/* GPU-13: dwords in A6_KMD_AMBLE_OFF restore IB */
	volatile uint64_t preempt_start_ts; /* CP_ALWAYS_ON ticks when switch was triggered */
	volatile uint64_t preempt_to_r0;    /* switches into Ring 0 (preemptions or idle switch) */
	volatile uint64_t preempt_to_r0_busy; /* true preemptions into Ring 0 while lower ring had work */
	volatile uint64_t preempt_to_r1;    /* switches into non-Ring-0 rings (legacy total) */
	volatile uint64_t preempt_sw_irqs;  /* CP_SW interrupts completed */
	volatile uint64_t preempt_ticks_sum;
	volatile uint64_t preempt_ticks_max;
	volatile uint64_t preempt_r0_sw_irqs;  /* GPU-54: CP_SW completions switching to Ring 0 */
	volatile uint64_t preempt_r0_ticks_sum;
	volatile uint64_t preempt_r0_ticks_max;
	volatile uint32_t preempt_errs;
	volatile uint32_t preempt_last_err;
};
bool a6_rb_has_room(struct a6_gpu *g, uint32_t nibs);
bool a6_rb_has_room_ring(struct a6_gpu *g, unsigned ring, uint32_t nibs);

/* ---- environment ---- */
uint32_t a6_rd(uint64_t pa);
void a6_wr(uint64_t pa, uint32_t v);
int a6_write(uint64_t pa, const void *buf, size_t len);	/* DRAM: any size; MMIO: words */
int a6_read(uint64_t pa, void *buf, size_t len);
void a6_delay_ms(unsigned ms);
void a6_delay_us(unsigned us);
void a6_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void a6_smc(uint64_t x[8]);				/* x0..x7 in, x0..x3 out */
const uint8_t *a6_firmware(const char *name, uint32_t *len);	/* NULL if missing */
uint64_t a6_pt_extra(uint32_t n);	/* PA of the nth 4K page table beyond the pool's arena; 0 = none */

/* ---- core ---- */
static inline uint64_t a6_pool_pa(const struct a6_gpu *g, uint64_t off) { return g->pool_pa + off; }
static inline uint64_t a6_pool_va(uint64_t off) { return A6_GVA_POOL + off; }

void a6_init_state(struct a6_gpu *g, uint64_t pool_pa);
int a6_power_up(struct a6_gpu *g);
int a6_slumber(struct a6_gpu *g);
int a6_wake(struct a6_gpu *g);	/* everything up to a working CP with the zap shader; 0 = ok */
int a6_recover(struct a6_gpu *g);	/* after a hang/fault: soft reset, CP re-init (mappings kept); 0 = ok */
bool a6_cx_up(void);
bool a6_gx_up(void);
bool a6_cp_running(const struct a6_gpu *g);	/* GX on and the CP runs our SQE */

/* 1036: GPU DCVS helpers */
int a6_perf_vote_fast(struct a6_gpu *g, uint32_t lvl);	/* HFI perf vote, ack polled every 20 us; 0 = ok */
uint32_t a6_level_khz(uint32_t lvl);			/* 0 past the table */
uint32_t a6_nlevels(void);				/* highest level number */
void a6_busy_counter_enable(void);			/* GMU POWER_COUNTER XOCLK_0 = GPU busy (Linux a6xx) */
uint64_t a6_busy_counter(void);				/* 19.2 MHz ticks the GPU was busy */

uint32_t a6_pkt7(uint32_t op, uint32_t cnt);
uint32_t a6_pkt4(uint32_t reg, uint32_t cnt);

/* Queue dwords into the ring, move WPTR, wait for rptr == wptr and !busy. what: log label or NULL. */
int a6_ring(struct a6_gpu *g, const uint32_t *dw, uint32_t n, const char *what, unsigned timeout_ms);
/* IB at iova, then WFI + fence write; waits for the fence. 0 = ok. */
int a6_submit_ib(struct a6_gpu *g, uint64_t iova, uint32_t dwords, unsigned timeout_ms);
/* The same without waiting: returns the fence value (0 = no ring space within timeout_ms) */
uint32_t a6_submit_ib_async(struct a6_gpu *g, uint64_t iova, uint32_t dwords, unsigned timeout_ms);
/*
 * Up to A6_SUBMIT_MAX IBs as Linux's a6xx_submit wraps them: CCU depth/colour invalidate, the IBs, then
 * the fence written by CACHE_FLUSH_TS (so everything the IBs wrote is in memory when it lands). No wait:
 * returns the fence, or 0 when the ring has no room within timeout_ms (0 = look once).
 */
#define A6_SUBMIT_MAX	16
#define A6_SUBMIT_MAX_HW	128	/* 1038: kern.sweet_gpu_ibmax up to this (ring: 27 + 4 x 128 = 539 of 8192 dwords) */
extern unsigned a6_submit_max;		/* 1038: IBs one submit may carry (default A6_SUBMIT_MAX) */
uint32_t a6_submit_ibs_ring(struct a6_gpu *g, unsigned ring, const uint64_t *iova, const uint32_t *dwords, unsigned n,
	unsigned timeout_ms, uint64_t wait_va, uint32_t wait_ref);	/* GPU-13 */
uint32_t a6_submit_ibs_async_wait(struct a6_gpu *g, const uint64_t *iova, const uint32_t *dwords, unsigned n,
	unsigned timeout_ms, uint64_t wait_va, uint32_t wait_ref);	/* 0989 */
#define A6_SCAN_WORD_OFF	0x3000ull	/* 0989: in the scratch page: the direct scanout's latched frame */
uint32_t a6_submit_ibs_async(struct a6_gpu *g, const uint64_t *iova, const uint32_t *dwords, unsigned n,
			     unsigned timeout_ms);
/*
 * 0999: the GPU interrupt (kgsl_3d0_irq). a6_irq_mask nonzero: RBBM_INT_0_MASK gets it at each CP init (and
 * a6_irq_enable now); a6_submit_irq: the fence's CACHE_FLUSH_TS raises CP_CACHE_FLUSH_TS (CP_EVENT_WRITE IRQ bit).
 * a6_irq_ack: RBBM_INT_0_STATUS, cleared (the line is level: before the handler returns).
 */
#define A6_INT_CP_SW			0x00000100u	/* a6xx.xml A6XX_RBBM_INT_0_MASK_CP_SW (GPU-13) */
#define A6_INT_CP_RB_DONE_TS		0x00020000u	/* a6xx.xml A6XX_RBBM_INT_0_MASK */
#define A6_INT_CP_CACHE_FLUSH_TS	0x00100000u
extern uint32_t a6_irq_mask;
extern int a6_submit_irq;
extern int a6_preempt_mode;	/* GPU-13: 0=off (single-ring), 1=L0/yield, 2=L1+GMEM, 3=L2+GMEM, 4=L1 no-GMEM */
extern int a6_hwcg;		/* GPU-39: Adreno 620 RBBM_CLOCK_CNTL* hardware clock gating (default 1) */
extern int a6_cp_protect;	/* GPU-39: Adreno 650-family CP_PROTECT register access protection (default 1) */
void a6_set_hwcg(bool on);
void a6_set_cp_protect(bool on);
void a6_irq_enable(uint32_t mask);
uint32_t a6_irq_ack(void);
/* GPU-13: dual-ring preemption IRQ/kick hooks & per-ring fence helpers */
void a6_preempt_irq_sw(struct a6_gpu *g);
void a6_preempt_irq_ts(struct a6_gpu *g);
void a6_preempt_kick(struct a6_gpu *g);
uint32_t a6_ring_fence_read(const struct a6_gpu *g, unsigned ring);
bool a6_ring_fence_done(const struct a6_gpu *g, unsigned ring, uint32_t seq);
bool a6_all_fences_done(const struct a6_gpu *g);
uint32_t a6_ring_rptr(const struct a6_gpu *g, unsigned ring);
uint64_t a6_submit_time_ring(const struct a6_gpu *g, unsigned ring, uint32_t seq);
/* Has the fence (from a6_submit_ib_async / a6_submit_ibs_ring) landed? (wraparound-safe, ring-tagged) */
bool a6_fence_done(const struct a6_gpu *g, uint32_t fence);
uint32_t a6_fence_read(const struct a6_gpu *g);
/* After a6_recover: the fence memory to the last fence submitted (lost work counts as done) */
void a6_fence_force(struct a6_gpu *g);
/* CP_ALWAYS_ON_COUNTER (19.2 MHz) */
uint64_t a6_timestamp(const struct a6_gpu *g);
/* GPU ticks (19.2 MHz) a landed fence's submit took (a6_submit_ibs_async stamps its start and idle end) */
#define A6_TS_OFF	0x1000ull	/* in the scratch page: 16-byte slots by fence (Ring 0) */
#define A6_TS_SLOTS	256u
static inline uint64_t a6_ring_off_of(unsigned ring)
{
	switch (ring & A6_RING_MASK) {
	case 1u: return A6_OFF_RING1;
	case 2u: return A6_OFF_RING2;
	case 3u: return A6_OFF_RING3;
	default: return A6_OFF_RING;
	}
}
static inline uint64_t a6_ts_off_of(unsigned ring)
{
	switch (ring & A6_RING_MASK) {
	case 1u: return A6_TS_OFF_R1;
	case 2u: return A6_TS_OFF_R2;
	case 3u: return A6_TS_OFF_R3;
	default: return A6_TS_OFF;
	}
}
uint64_t a6_submit_time(const struct a6_gpu *g, uint32_t fence);
struct nami_gpu_device_info;
bool a6_get_device_info(struct nami_gpu_device_info *out);

/* 4K pages (AP=01, NC) at iova -> pa; tables from the arena. Then a6_tlb_flush. */
int a6_map(struct a6_gpu *g, uint64_t iova, uint64_t pa, uint64_t size);
int a6_map_pages(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t page_size);
int a6_map_pages_prot(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t page_size, bool ro);
void a6_unmap(struct a6_gpu *g, uint64_t iova, uint64_t size);	/* clear 4K entries; then a6_tlb_flush */
void a6_unmap_high(struct a6_gpu *g);	/* drop all mappings above 1 GB, reset the arena */
void a6_tlb_flush(const struct a6_gpu *g);
/* 1039: with a6_map_check set, a6_map/a6_map_pages note whether any 4K entry they wrote was valid before */
extern int a6_map_check;
extern int a6_map_replaced;
/* 1316: 2 MB blocks / 64 KB contiguous-hint groups where the addresses allow (kern.sweet_gpu_bigmap) */
int a6_map_pages_big(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages);
int a6_map_pages_big_prot(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages, bool ro);
extern uint32_t a6_map_big_blocks, a6_map_big_contig;
extern int a6_map_attridx;	/* 1317: their MAIR attribute index (kern.sweet_gpu_llcc: 2) */
#define A6_UNMAP_BLOCKS_MAX	64
extern uint32_t a6_unmap_nblocks;	/* the 2 MB blocks the last a6_unmap cleared ... */
extern uint64_t a6_unmap_block_va[A6_UNMAP_BLOCKS_MAX];	/* ... and their VAs (the first 64) */
int a6_clear_fault(const struct a6_gpu *g);	/* 1 if an SMMU fault was cleared */
uint32_t a6_fault_status(const struct a6_gpu *g, uint64_t *far, uint32_t *fsynr0);

/*
 * Scaled, filtered 2D blit (the one Mesa's turnip emits for vkCmdBlitImage
 * on the A640, work/gpu/cap-blit): BGRA8 linear -> BGRA8 linear, pitches
 * multiples of 64 bytes. Writes the IB into dw (A6_BLIT_MAX_DW) and returns
 * its length.
 */
struct a6_blit {
	uint64_t src_iova;
	uint32_t src_w, src_h, src_pitch;
	uint32_t sx, sy, sw, sh;		/* source rectangle */
	uint64_t dst_iova;
	uint32_t dst_pitch;
	uint32_t dx, dy, dw, dh;		/* destination rectangle */
	bool filter;				/* bilinear */
	bool blend;				/* source-over alpha blend */
	bool premul;				/* 1263: with blend, the source is premultiplied: ONE, ONE_MINUS_SRC_ALPHA */
	bool clip;				/* write only inside the scissor: */
	uint32_t cx0, cy0, cx1, cy1;		/* destination, inclusive */
	bool ubwc;				/* 1324: UBWC BGRA8 source (WZYX + TILE6_3 + FLAGS) */
	uint32_t ubwc_meta, ubwc_meta_pitch;
	uint32_t ubwc_data, ubwc_data_pitch;
};
#define A6_BLIT_MAX_DW	256
uint32_t a6_blit_begin(const struct a6_gpu *g, uint32_t *dw);
uint32_t a6_blit_one(const struct a6_gpu *g, const struct a6_blit *b, uint32_t *dw, bool barrier);
uint32_t a6_blit_end(const struct a6_gpu *g, uint32_t *dw);
uint32_t a6_blit_ib(const struct a6_gpu *g, const struct a6_blit *b, uint32_t *dw);

#define A6_CP_NOP		0x10
#define A6_CP_WAIT_FOR_IDLE	0x26
#define A6_CP_BLIT		0x2c
#define A6_CP_MEM_WRITE		0x3d
#define A6_CP_INDIRECT_BUFFER	0x3f
#define A6_CP_EVENT_WRITE	0x46
#define A6_CP_ME_INIT		0x48
#define A6_CP_SET_AMBLE		0x55	/* GPU-13: KMD_AMBLE (type 3) post-switch-out register restore IB */
#define A6_CP_SET_PSEUDO_REG	0x56	/* GPU-13: preemption save/counter pseudo-registers */
#define A6_CP_SET_PROTECTED_MODE 0x5f	/* GPU-13: toggle CP_PROTECT from ringbuffer */
#define A6_CP_SET_MARKER	0x65	/* GPU-13: RM6_IB1LIST_START (0xd) / END (0xe) */
#define A6_CP_SET_SECURE_MODE	0x66
#define A6_CP_CONTEXT_SWITCH_YIELD 0x6b	/* GPU-13: yield point for preemption */
#define A6_CP_MEMCPY		0x75

/* Register/state access for status and dumps (loaded at boot via nami_soc_pa()) */
#define A6_GPU_BASE		a6_pa_gpu
#define A6_GPUCC		a6_pa_gpucc
#define A6_SMMU			a6_pa_smmu
#define A6_GREG(o)		(A6_GPU_BASE + 4ull * (o))
#define A6_SMMU_CB(n)		(A6_SMMU + 0x8000 + 0x1000ull * (n))
#define A6_FSR_FAULT		0xc00001feu
#define A6_GMEM_LOG_OFF		0x91000ull
#define A6_GMU_LOG_VA		a6_gmu_log_va()
#define A6_GMU_LOG_SIZE		0x4000u

#endif

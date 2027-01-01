/*
 * 1270 redfin (venus-iommu): /dev/vmmu, real page tables for the Venus SMMU bank (zero-copy video buffers).
 *
 * Today Venus sees one fixed RAM window (1057: 0xa2600000-0xaca00000, IOVA = PA, 2 MB blocks) through the bank
 * venusctl/venusd set up in userland (phone/video/smmu.c smmu_window: SMRs 0x1380/0x60 + 0x1360, 4 KB granule,
 * T0SZ 25, L1 table at 0xa29fe000 in the queue block, ASID = bank number, nG PTEs). Every frame is copied through
 * /dev/pmem into that window. This driver adds 4 KB page mappings of ANY memory to the same bank, so Venus reads
 * camera IOSurfaces and writes decoded pictures into IOSurfaces directly, and buffer sets are not limited to the
 * window:
 *
 *   ioctl VMMU_ATTACH {cb, l1}   the bank userland routes the video streams to and its L1 table (0 = read TTBR0);
 *                                the kernel owns L1 slots 0-1 (IOVA 0-2 GB): own L2 + L3 tables (cached kernel
 *                                pages, cleaned to PoC after every write), slot 2+ (the window) stays userland's
 *   ioctl VMMU_MAP {addr,len | surface, iova, flags} -> {iova, handle, plen, info}
 *                                pins a user range (IOMemoryDescriptor prepare, as NativeAdrenoMethodBoImport) or
 *                                retains an IOSurface by id (SweetSurface memory: no user mapping needed), maps its
 *                                4 KB pages at a free IOVA in 0x40000000-0x80000000 (or the fixed IOVA asked, from
 *                                0x01000000), attr 0 (Normal non-cacheable for the device), AP RW (flags bit 0: RO);
 *                                cleaned+invalidated once by physical page (flags bit 1: skip)
 *   ioctl VMMU_UNMAP {iova}      PTEs cleared, cleaned, TLBIASID + TLBSYNC, then unpinned/released
 *   ioctl VMMU_SYNC {iova,off,len,op}   CPU cache maintenance by physical page (Venus is not IO-coherent: stock
 *                                venus_ns has no dma-coherent, maps with prot 0xb = no IOMMU_CACHE): op 1 clean
 *                                (CPU wrote, Venus reads), 2 clean+invalidate (Venus wrote, CPU reads)
 *   ioctl VMMU_STATUS            bank, maps, bytes, tables, FSR/FAR/FSYNR0 + the faulting SID (CBFRSYNRA)
 *   ioctl VMMU_DETACH            unmaps everything (also done when the last client closes)
 *
 * Each open gets its own minor (clone node): its mappings are torn down when it closes (process exit included),
 * before the pages are released. Faults are logged once per new FSR/FAR at every call and in STATUS.
 * Switch: RW sysctl kern.sweet_vmmu, 0 (default) = /dev/vmmu refuses ATTACH and MAP (today's behaviour: window
 * only), 1 = on. Turning it off keeps live mappings until they are unmapped.
 *
 * Klog: "SWEET VMMU: ..." (attach, first map of a client, unmap-all, faults).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include "nami_stall.h"
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioccom.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <miscfs/devfs/devfs.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

/* QcomSMMU: uses portable nami_kpi_kvtophys/nami_kpi_alloc_contig/nami_kpi_mtx_*. */
/* iokit/Kernel/arm/SweetVideoMMU.cpp */
/* DMA pinning via nami_kpi_dma_* from core/nami_kpi.h (SYS-43). */
void sweet_vmmu_init(void);

struct vmmu_attach {
	uint32_t cb;            /* in: bank (userland's window bank) */
	uint32_t flags;
	uint64_t l1;            /* in: its L1 table PA (0: read from TTBR0); out: the one used */
};
struct vmmu_map {
	uint64_t addr;          /* in: user address (4 KB aligned), or 0 with surface */
	uint64_t len;           /* in: bytes (user range) */
	uint32_t surface;       /* in: IOSurface id (addr 0) */
	uint32_t flags;         /* in: bit 0 = device read-only, bit 1 = no clean+invalidate at map, bit 2 = addr is a
	                         * physical range outside XNU RAM */
	uint64_t iova;          /* in: 0 = allocate, else a fixed 4 KB aligned IOVA; out: IOVA */
	uint64_t handle;        /* out: = iova (for unmap) */
	uint64_t plen;          /* out: mapped bytes (4 KB multiple) */
	uint32_t info[4];       /* out: surface width, height, bytesPerRow, pixelFormat */
};
struct vmmu_sync {
	uint64_t iova;
	uint64_t off;
	uint64_t len;           /* 0 = to the end of the mapping */
	uint32_t op;            /* 1 clean, 2 clean+invalidate */
	uint32_t pad;
};
struct vmmu_status {
	uint32_t cb, maps, tables, faults;
	uint32_t fsr, fsynr0, sid, enabled;
	uint64_t far, bytes, l1, pad;
};
#define VMMU_ATTACH     _IOWR('V', 1, struct vmmu_attach)
#define VMMU_MAP        _IOWR('V', 2, struct vmmu_map)
#define VMMU_UNMAP      _IOW('V', 3, uint64_t)
#define VMMU_SYNC       _IOW('V', 4, struct vmmu_sync)
#define VMMU_STATUS     _IOR('V', 5, struct vmmu_status)
#define VMMU_DETACH     _IO('V', 6)

#include <pexpert/arm64/nami_board.h>
#include "nami_kpi.h"
#include "nami_fdt.h"
#include "nami_iommu.h"
#include "nami_iface.h"
#include "nami_mdss_profile.h"
static uint64_t vmu_smmu_pa;
static int mdp_cb = -1;
static int vmu_discover_mdp_cb(vm_offset_t smmu_base, uint32_t *smr_idx_out,
    uint32_t *sid_out, uint32_t *mask_out);
#define VM_IOVA_LO      0x01000000ULL   /* fixed maps from here (the CP non-pixel range included: CVP test) */
#define VM_IOVA_HI      0x80000000ULL   /* L1 slots 0-1; slot 2 holds the window (0xa2600000-) */
#define VM_POOL_LO      0x40000000ULL   /* allocated IOVAs */
#define VM_GAP          0x10000ULL      /* unmapped gap after each allocated mapping: an overrun faults */
#define VM_MAPS         1024
#define VM_CLIENTS      16
#define VM_MINORS       256
#define VM_NL3          (VM_IOVA_HI >> 21)      /* 1024 L3 tables of 2 MB */
#define VM_PTE_PAGE     (3ULL | 1ULL << 6 | 2ULL << 8 | 1ULL << 10 | 1ULL << 11 | 3ULL << 53)  /* attr 0, AP 01, SH 2, AF, nG, XN */
#define VM_PTE_RO       (1ULL << 7)
#define VM_PTE_TABLE    3ULL

struct vmu_ent {
	uint64_t iova, len;
	void *pin;
	uint32_t surface;
	int client;
};
static struct vmu_ent vmu_ents[VM_MAPS];
static unsigned vmu_nents;
static uint8_t vmu_minor_open[VM_MINORS];
static unsigned vmu_open_count;
static int vmu_clone_next;
static int vmu_enabled = 1;              /* kern.sweet_vmmu (1670: default 1) */
static int vmu_cb = -1;
static uint64_t vmu_asid, vmu_l1;         /* the bank's ASID, L1 table PA (userland's) */
static vm_offset_t vmu_smmu;             /* the whole SMMU (1 MB device mapping) */
static uint32_t vmu_psize, vmu_npage;
static struct { vm_offset_t va; uint64_t pa; } vmu_l2[2], vmu_l3[VM_NL3];
static vm_offset_t vmu_pool_va;          /* 64 KB chunks carved into 4 KB tables */
static uint64_t vmu_pool_pa;
static unsigned vmu_pool_used = 16, vmu_tables;
static uint64_t vmu_bytes;
static uint32_t vmu_last_fsr, vmu_faults;
static uint64_t vmu_last_far;

static int vmu_sync(int client, struct vmmu_sync *s);
static nami_kpi_mtx_t sweet_vmmu_lock;
static nami_kpi_mtx_t sweet_mdpmmu_lock;

static inline volatile uint32_t *
vmu_reg(uint64_t off)
{
	return (volatile uint32_t *)(vmu_smmu + off);
}
static inline uint64_t
vmu_cbp(void)
{
	return (uint64_t)vmu_npage * vmu_psize + (uint64_t)vmu_cb * vmu_psize;
}

/* a zeroed 4 KB table: VA + PA (cached kernel memory, cleaned to PoC by the writer) */
static int
vmu_table(vm_offset_t *va, uint64_t *pa)
{
	if (vmu_pool_used >= 16) {
		vm_offset_t v = 0;
		if (nami_kpi_alloc_contig(&v, 0x10000, PAGE_MASK, 0,
		    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) != KERN_SUCCESS) {
			return ENOMEM;
		}
		uint64_t pa64 = nami_kpi_kvtophys(v);
		if (!pa64) {
			nami_kpi_kmem_free(v, 0x10000);
			return ENOMEM;
		}
		vmu_pool_va = v;
		vmu_pool_pa = pa64;
		nami_kpi_dcache_op(v, 0x10000, NAMI_DCACHE_CLEAN);
		vmu_pool_used = 0;
	}
	*va = vmu_pool_va + 0x1000ULL * vmu_pool_used;
	*pa = vmu_pool_pa + 0x1000ULL * vmu_pool_used;
	vmu_pool_used++;
	vmu_tables++;
	return 0;
}

static void
vmu_tlb_flush(void)
{
	uint64_t cbp = vmu_cbp();
	__builtin_arm_dsb(0xb);         /* ISH: the cleaned PTEs before the invalidate */
	nami_mmio_enter("vmmu_tlb", vmu_smmu_pa + cbp + 0x610);
	*vmu_reg(cbp + 0x610) = (uint32_t)vmu_asid;       /* TLBIASID */
	*vmu_reg(cbp + 0x7f0) = 0;                       /* TLBSYNC */
	for (int i = 0; i < 100000 && (*vmu_reg(cbp + 0x7f4) & 1); i++) {
		__builtin_arm_dsb(0xf);
	}
	nami_mmio_exit();
	if (*vmu_reg(cbp + 0x7f4) & 1) {
		printf("SWEET VMMU: CB%d TLBSYNC timeout\n", vmu_cb);
	}
}

/* fault check (logged once per new FSR/FAR); out: status */
static void
vmu_fault_check(struct vmmu_status *st)
{
	if (vmu_cb < 0) {
		return;
	}
	uint64_t cbp = vmu_cbp();
	uint32_t fsr = *vmu_reg(cbp + 0x58) & 0xc00001feu, fsynr0 = *vmu_reg(cbp + 0x68);	/* fault bits only (not FORMAT) */
	uint64_t far = (uint64_t)*vmu_reg(cbp + 0x60) | ((uint64_t)*vmu_reg(cbp + 0x64) << 32);
	uint32_t sid = *vmu_reg(vmu_psize + 0x400 + 4ULL * (uint32_t)vmu_cb) & 0xffff;      /* CBFRSYNRA */
	if (fsr && (fsr != vmu_last_fsr || far != vmu_last_far)) {
		vmu_faults++;
		printf("SWEET VMMU: CB%d fault FSR 0x%x FAR 0x%llx FSYNR0 0x%x SID 0x%x (%s)\n", vmu_cb, fsr, far, fsynr0, sid,
		    far >= VM_IOVA_LO && far < VM_IOVA_HI ? "in the page-table range" : "outside it");
	}
	vmu_last_fsr = fsr;
	vmu_last_far = far;
	if (st) {
		st->fsr = fsr;
		st->fsynr0 = fsynr0;
		st->far = far;
		st->sid = sid;
	}
}

/* L1 slots 0-1 -> our L2 tables (userland's smmu_window may have zeroed its L1 since the last call) */
static int
vmu_l1_fix(void)
{
	if (vmu_l1 == 0 || (vmu_l1 & 0xfffULL) != 0 || nami_kpi_pmap_valid_address(vmu_l1)) {
		printf("SWEET VMMU: refusing invalid L1 table PA 0x%llx\n", vmu_l1);
		return EINVAL;
	}
	vm_offset_t m = nami_kpi_io_map(vmu_l1 & ~0x3fffULL, 0x4000, NAMI_IO_MAP_DEVICE);
	if (!m) {
		return ENOMEM;
	}
	volatile uint64_t *l1 = (volatile uint64_t *)(m + (vmu_l1 & 0x3fffULL));
	int fixed = 0;
	for (int s = 0; s < 2; s++) {
		uint64_t want = vmu_l2[s].pa | VM_PTE_TABLE;
		if (l1[s] != want) {
			fixed |= l1[s] != 0 ? 2 : 1;
			l1[s] = want;
		}
	}
	__builtin_arm_dsb(0xf);
	nami_kpi_io_unmap(m, 0x4000);
	if (fixed & 2) {
		printf("SWEET VMMU: L1 slots 0-1 at 0x%llx held other entries: replaced\n", vmu_l1);
	}
	if (fixed) {
		vmu_tlb_flush();
	}
	return 0;
}

static int
vmu_attach(struct vmmu_attach *a)
{
	if (!vmu_smmu) {
		if (!nami_soc_pa(NAMI_PA_APPS_SMMU, &vmu_smmu_pa)) {
			printf("SWEET VMMU: missing apps_smmu board address, skipping\n");
			return ENODEV;
		}
		vmu_smmu = nami_kpi_io_map(vmu_smmu_pa, 0x100000, NAMI_IO_MAP_DEVICE);
		if (!vmu_smmu) {
			return ENOMEM;
		}
	}
	uint32_t id1 = *(volatile uint32_t *)(vmu_smmu + 0x24);
	vmu_psize = (id1 >> 31) ? 0x10000 : 0x1000;
	vmu_npage = 1u << (((id1 >> 28) & 7) + 1);
	if (a->cb >= (id1 & 0xff) || (uint64_t)(vmu_npage + a->cb + 1) * vmu_psize > 0x100000) {
		return EINVAL;
	}
	int reserved_mdp_cb = __atomic_load_n(&mdp_cb, __ATOMIC_ACQUIRE);
	if (reserved_mdp_cb < 0) {
		reserved_mdp_cb = vmu_discover_mdp_cb(vmu_smmu, NULL, NULL, NULL);
	}
	if (reserved_mdp_cb >= 0 && a->cb == (uint32_t)reserved_mdp_cb) {
		printf("SWEET VMMU: CB%u is reserved for MDP SMMU: refused\n", a->cb);
		return EBUSY;
	}
	if (vmu_nents && (int)a->cb != vmu_cb) {
		return EBUSY;   /* live mappings in another bank */
	}
	uint64_t cbp = (uint64_t)vmu_npage * vmu_psize + (uint64_t)a->cb * vmu_psize;
	uint64_t ttbr = (uint64_t)*(volatile uint32_t *)(vmu_smmu + cbp + 0x20) |
	    ((uint64_t)*(volatile uint32_t *)(vmu_smmu + cbp + 0x24) << 32);
	uint32_t tcr = *(volatile uint32_t *)(vmu_smmu + cbp + 0x30), sctlr = *(volatile uint32_t *)(vmu_smmu + cbp);
	uint64_t l1 = ttbr & 0xfffffffff000ULL;
	if (l1 == 0 || nami_kpi_pmap_valid_address(l1)) {
		printf("SWEET VMMU: CB%u TTBR0 L1 0x%llx is invalid or in XNU RAM: refused\n", a->cb, l1);
		return EINVAL;
	}
	if (a->l1 && a->l1 != l1) {
		printf("SWEET VMMU: CB%u TTBR0 0x%llx is not the L1 table 0x%llx asked for: refused\n", a->cb, ttbr, a->l1);
		return EINVAL;
	}
	if (!(sctlr & 1) || (tcr & 0x3f) != 25 || ((tcr >> 14) & 3) != 0) {
		printf("SWEET VMMU: CB%u SCTLR 0x%x TCR 0x%x: not a translating 4 KB / T0SZ 25 bank: refused\n", a->cb, sctlr, tcr);
		return EINVAL;
	}
	for (int s = 0; s < 2; s++) {
		if (!vmu_l2[s].va) {
			int e = vmu_table(&vmu_l2[s].va, &vmu_l2[s].pa);
			if (e) {
				return e;
			}
		}
	}
	int prev_cb = vmu_cb;
	uint64_t prev_asid = vmu_asid, prev_l1 = vmu_l1;
	vmu_cb = (int)a->cb;
	vmu_asid = ttbr >> 48;
	vmu_l1 = l1;
	a->l1 = l1;
	int e = vmu_l1_fix();
	if (e) {
		vmu_cb = prev_cb;
		vmu_asid = prev_asid;
		vmu_l1 = prev_l1;
		return e;
	}
	vmu_tlb_flush();
	printf("SWEET VMMU: attached to CB%d (ASID %llu, L1 0x%llx, SCTLR 0x%x, TCR 0x%x): IOVA 0x%llx-0x%llx page tables, %u maps\n",
	    vmu_cb, vmu_asid, vmu_l1, sctlr, tcr, VM_IOVA_LO, VM_IOVA_HI, vmu_nents);
	return 0;
}

static uint64_t *
vmu_pte(uint64_t iova, int alloc)
{
	unsigned i3 = (unsigned)(iova >> 21);
	if (!vmu_l3[i3].va) {
		if (!alloc || vmu_table(&vmu_l3[i3].va, &vmu_l3[i3].pa)) {
			return NULL;
		}
		uint64_t *l2 = (uint64_t *)vmu_l2[iova >> 30].va;
		uint64_t *d = &l2[(iova >> 21) & 511];
		*d = vmu_l3[i3].pa | VM_PTE_TABLE;
		nami_kpi_dcache_op((uint64_t)(uintptr_t)d, 8, NAMI_DCACHE_CLEAN);
	}
	return &((uint64_t *)vmu_l3[i3].va)[(iova >> 12) & 511];
}

static bool
vmu_overlaps(uint64_t iova, uint64_t len, uint64_t gap)
{
	for (unsigned i = 0; i < vmu_nents; i++) {
		if (iova < vmu_ents[i].iova + vmu_ents[i].len + gap && vmu_ents[i].iova < iova + len + gap) {
			return true;
		}
	}
	return false;
}

static uint64_t
vmu_alloc_iova(uint64_t len)
{
	if (!len || len > VM_IOVA_HI - VM_POOL_LO) {
		return 0;
	}
	uint64_t a = VM_POOL_LO;
	for (;;) {
		bool moved = false;
		for (unsigned i = 0; i < vmu_nents; i++) {
			uint64_t e = vmu_ents[i].iova + vmu_ents[i].len + VM_GAP;
			if (a < e && vmu_ents[i].iova < a + len + VM_GAP) {
				a = (e + 0xffffULL) & ~0xffffULL;
				moved = true;
			}
		}
		if (a + len > VM_IOVA_HI) {
			return 0;
		}
		if (!moved) {
			return a;
		}
	}
}

/* write (pa != 0) or clear (pa == 0) the PTEs of [iova, iova+len); dirty PTE lines cleaned per L3 table run */
static int
vmu_set_ptes(uint64_t iova, uint64_t len, void *pin, uint64_t flags)
{
	uint64_t o = 0;
	while (o < len) {
		uint64_t *p = vmu_pte(iova + o, pin != NULL);
		uint64_t run = 0x200000ULL - ((iova + o) & 0x1fffffULL);
		if (run > len - o) {
			run = len - o;
		}
		if (p == NULL) {
			if (pin != NULL) {
				return ENOMEM;
			}
			o += run;       /* never mapped */
			continue;
		}
		for (uint64_t k = 0; k < run; k += 0x1000) {
			if (pin != NULL) {
				uint64_t pa = nami_kpi_dma_get_segment((nami_dma_pin_t)pin, o + k, NULL, NULL);
				if (!pa || (pa & 0xfff)) {
					return EFAULT;
				}
				p[k >> 12] = pa | VM_PTE_PAGE | ((flags & 1) ? VM_PTE_RO : 0);
			} else {
				p[k >> 12] = 0;
			}
		}
		nami_kpi_dcache_op((uint64_t)(uintptr_t)p, (size_t)((run >> 12) * 8), NAMI_DCACHE_CLEAN);
		o += run;
	}
	return 0;
}

static void *
vmu_drop_locked(unsigned i, bool flush)
{
	struct vmu_ent *e = &vmu_ents[i];
	void *pin = e->pin;
	vmu_set_ptes(e->iova, e->len, NULL, 0);
	if (flush) {
		vmu_tlb_flush();
	}
	vmu_bytes -= e->len;
	vmu_ents[i] = vmu_ents[--vmu_nents];
	return pin;
}

static int
vmu_map(int client, struct vmmu_map *m)
{
	if (vmu_cb < 0) {
		return ENXIO;
	}
	if (vmu_nents >= VM_MAPS) {
		return ENOSPC;
	}
	int err = 0;
	uint64_t len = 0;
	void *pin = NULL;
	bzero(m->info, sizeof(m->info));
	if (m->addr && (m->flags & 4)) {
		/* a physical range outside XNU RAM (window / carve-out memory, e.g. hyp-assigned to a CP VM) */
		if ((m->addr & 0xfff) || !m->len || m->len > 0x10000000ULL) {
			return EINVAL;
		}
		len = (m->len + 0xfffULL) & ~0xfffULL;
		if (m->addr > UINT64_MAX - len) {
			return EINVAL;
		}
		for (uint64_t o = 0; o < len; o += 0x1000) {
			if (nami_kpi_pmap_valid_address(m->addr + o)) {
				printf("SWEET VMMU: physical map of 0x%llx refused: XNU RAM\n", m->addr + o);
				return EPERM;
			}
		}
		pin = (void *)nami_kpi_dma_pin_phys(m->addr, len, &err);
		m->flags |= 2;  /* no cache maintenance: not XNU RAM */
	} else if (m->addr) {
		if ((m->addr & 0xfff) || !m->len || m->len > 0x40000000ULL) {
			return EINVAL;
		}
		len = (m->len + 0xfffULL) & ~0xfffULL;
		if (m->addr > UINT64_MAX - len) {
			return EINVAL;
		}
		nami_kpi_mtx_unlock(sweet_vmmu_lock);       /* pinning may fault pages in */
		pin = (void *)nami_kpi_dma_pin_user(current_task(), m->addr, len, &err);
		nami_kpi_mtx_lock(sweet_vmmu_lock);
	} else if (m->surface) {
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		struct nami_dma_surface_info sinfo = { 0 };
		pin = (void *)nami_kpi_dma_pin_surface(m->surface, &len, &sinfo, &err);
		if (pin != NULL) {
			m->info[0] = sinfo.width;
			m->info[1] = sinfo.height;
			m->info[2] = sinfo.bytes_per_row;
			m->info[3] = sinfo.pixel_format;
		}
		nami_kpi_mtx_lock(sweet_vmmu_lock);
		if (pin != NULL && (!len || len > VM_IOVA_HI - VM_IOVA_LO)) {
			err = EINVAL;
			goto fail_unpin;
		}
		len = (len + 0xfffULL) & ~0xfffULL;
	} else {
		return EINVAL;
	}
	if (pin == NULL) {
		return err ? err : EFAULT;
	}
	if (vmu_cb < 0 || vmu_nents >= VM_MAPS) {
		err = ENXIO;
		goto fail_unpin;
	}
	uint64_t iova = m->iova;
	if (iova) {
		if ((iova & 0xfff) || iova < VM_IOVA_LO || iova >= VM_IOVA_HI || len > VM_IOVA_HI - iova ||
		    vmu_overlaps(iova, len, 0)) {
			err = EADDRINUSE;
			goto fail_unpin;
		}
	} else if (!(iova = vmu_alloc_iova(len))) {
		err = ENOSPC;
		goto fail_unpin;
	}
	err = vmu_l1_fix();
	if (err) {
		printf("SWEET VMMU: map of %llu KB at 0x%llx failed: L1 fix (%d)\n", len >> 10, iova, err);
		goto fail_unpin;
	}
	err = vmu_set_ptes(iova, len, pin, m->flags);
	if (err) {
		vmu_set_ptes(iova, len, NULL, 0);
		vmu_tlb_flush();
		printf("SWEET VMMU: map of %llu KB at 0x%llx failed (%d)\n", len >> 10, iova, err);
		goto fail_unpin;
	}
	vmu_tlb_flush();         /* MMU-500 may hold a walk-cache entry from before (an unmapped neighbour) */
	vmu_ents[vmu_nents++] = (struct vmu_ent){ .iova = iova, .len = len, .pin = pin, .surface = m->surface, .client = client };
	if (!(m->flags & 2)) {
		/* clean+invalidate the whole buffer once: a surface is bzero'd through a cached kernel mapping when it is
		 * created, and such dirty lines evicted later would land on what Venus wrote (flags bit 1: skip) */
		struct vmmu_sync sy = { .iova = iova, .op = 2 };
		(void)vmu_sync(client, &sy);
	}
	vmu_bytes += len;
	m->iova = iova;
	m->handle = iova;
	m->plen = len;
	vmu_fault_check(NULL);
	return 0;

fail_unpin:
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	nami_kpi_dma_unpin((nami_dma_pin_t)pin);
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	return err;
}

static int
vmu_find(uint64_t iova)
{
	for (unsigned i = 0; i < vmu_nents; i++) {
		if (vmu_ents[i].iova == iova) {
			return (int)i;
		}
	}
	return -1;
}

static int
vmu_sync(int client, struct vmmu_sync *s)
{
	int i = -1;
	for (unsigned k = 0; k < vmu_nents; k++) {
		if (s->iova >= vmu_ents[k].iova && s->iova < vmu_ents[k].iova + vmu_ents[k].len &&
		    (client < 0 || vmu_ents[k].client == client)) {
			i = (int)k;
			break;
		}
	}
	if (i < 0) {
		return ENOENT;
	}
	struct vmu_ent *e = &vmu_ents[i];
	uint64_t base = s->iova - e->iova;
	if (s->off > e->len - base) {
		return EINVAL;
	}
	uint64_t off = base + s->off;
	uint64_t avail = e->len - off;
	uint64_t len = s->len ? s->len : avail;
	if (len > avail || (s->op != 1 && s->op != 2)) {
		return EINVAL;
	}
	uint64_t end = off + len;
	for (uint64_t o = off & ~0xfffULL; o < end; o += 0x1000) {
		uint64_t pa = nami_kpi_dma_get_segment((nami_dma_pin_t)e->pin, o, NULL, NULL);
		if (!pa || !nami_kpi_pmap_valid_address(pa)) {
			continue;       /* not XNU RAM (a physical surface: mapped uncached anyway) */
		}
		uint64_t a = o < off ? off : o, b = o + 0x1000 < end ? o + 0x1000 : end;
		if (s->op == 1) {
			nami_kpi_dcache_op(pa + (a - o), (size_t)(b - a), NAMI_DCACHE_CLEAN | NAMI_DCACHE_PHYS);
		} else {
			flush_dcache64(pa + (a - o), (unsigned)(b - a), TRUE);
		}
	}
	return 0;
}

static void
vmu_drop_client(int client, const char *why)
{
	unsigned total_n = 0;
	uint64_t total_bytes = 0;
	void *pins[16];

	for (;;) {
		unsigned batch = 0;
		for (unsigned i = 0; i < vmu_nents && batch < 16;) {
			if (client == -1 || vmu_ents[i].client == client) {
				total_bytes += vmu_ents[i].len;
				pins[batch++] = vmu_drop_locked(i, false);
				total_n++;
			} else {
				i++;
			}
		}
		if (batch == 0) {
			break;
		}
		vmu_tlb_flush();
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		for (unsigned k = 0; k < batch; k++) {
			nami_kpi_dma_unpin((nami_dma_pin_t)pins[k]);
		}
		nami_kpi_mtx_lock(sweet_vmmu_lock);
	}
	if (total_n) {
		printf("SWEET VMMU: client %d %s: %u mappings (%llu KB) unmapped\n", client, why, total_n, total_bytes >> 10);
	}
}

/* vmu_minor_open[]: 0 = free, 1 = reserved by vmu_clone, 2 = open */
static int
vmu_open(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int c = minor(dev);
	if (c < 0 || c >= VM_MINORS) {
		return EMFILE;
	}
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = 0;
	if (vmu_minor_open[c] == 1) {
		vmu_minor_open[c] = 2;
	} else if (vmu_minor_open[c] == 2) {
		err = EBUSY;
	} else if (vmu_open_count >= VM_CLIENTS) {
		err = EMFILE;
	} else {
		vmu_minor_open[c] = 2;
		vmu_open_count++;
	}
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	return err;
}

static int
vmu_close(dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	int c = minor(dev);
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	vmu_fault_check(NULL);
	vmu_drop_client(c, "closed");
	if (c >= 0 && c < VM_MINORS && vmu_minor_open[c]) {
		vmu_minor_open[c] = 0;
		if (vmu_open_count > 0) {
			vmu_open_count--;
		}
	}
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	return 0;
}

static int
vmu_clone(dev_t dev, int action)
{
	int m = -1;
	if (action == DEVFS_CLONE_ALLOC) {
		nami_kpi_mtx_lock(sweet_vmmu_lock);
		if (vmu_open_count < VM_CLIENTS) {
			for (int k = 0; k < VM_MINORS; k++) {
				int i = (vmu_clone_next + k) % VM_MINORS;
				if (!vmu_minor_open[i]) {
					vmu_minor_open[i] = 1;
					vmu_open_count++;
					m = i;
					vmu_clone_next = (i + 1) % VM_MINORS;
					break;
				}
			}
		}
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		if (m < 0) {
			m = VM_MINORS;         /* vmu_open refuses it (EMFILE) */
		}
	} else if (action == DEVFS_CLONE_FREE) {
		int c = minor(dev);
		nami_kpi_mtx_lock(sweet_vmmu_lock);
		if (c >= 0 && c < VM_MINORS && vmu_minor_open[c] == 1) {
			vmu_minor_open[c] = 0;
			if (vmu_open_count > 0) {
				vmu_open_count--;
			}
		}
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		m = 0;
	}
	return m;
}

static int
vmu_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
	int client = minor(dev), err = 0;
	void *unpin = NULL;
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	if (!vmu_enabled && (cmd == VMMU_ATTACH || cmd == VMMU_MAP)) {
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		return ENODEV;
	}
	vmu_fault_check(NULL);
	switch (cmd) {
	case VMMU_ATTACH:
		err = vmu_attach((struct vmmu_attach *)data);
		break;
	case VMMU_MAP:
		err = vmu_map(client, (struct vmmu_map *)data);
		break;
	case VMMU_UNMAP: {
		int i = vmu_find(*(uint64_t *)data);
		if (i < 0 || vmu_ents[i].client != client) {
			err = ENOENT;
		} else {
			unpin = vmu_drop_locked((unsigned)i, true);
		}
		break;
	}
	case VMMU_SYNC:
		err = vmu_sync(client, (struct vmmu_sync *)data);
		break;
	case VMMU_STATUS: {
		struct vmmu_status *st = (struct vmmu_status *)data;
		bzero(st, sizeof(*st));
		st->cb = (uint32_t)vmu_cb;
		st->maps = vmu_nents;
		st->tables = vmu_tables;
		st->bytes = vmu_bytes;
		st->l1 = vmu_l1;
		st->enabled = (uint32_t)vmu_enabled;
		vmu_fault_check(st);
		st->faults = vmu_faults;
		break;
	}
	case VMMU_DETACH:
		vmu_drop_client(client, "detached");
		break;
	default:
		err = ENOTTY;
	}
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	if (unpin != NULL) {
		nami_kpi_dma_unpin((nami_dma_pin_t)unpin);
	}
	return err;
}

static const struct cdevsw sweet_vmmu_cdevsw = {
	.d_open       = vmu_open,
	.d_close      = vmu_close,
	.d_read       = eno_rdwrt,
	.d_write      = eno_rdwrt,
	.d_ioctl      = vmu_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0,
};

static int
sysctl_sweet_vmmu SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, vmu_enabled, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	vmu_enabled = value;
	unsigned nents = vmu_nents;
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	printf("SWEET VMMU: kern.sweet_vmmu %d (%u live mappings)\n", value, nents);
	return 0;
}

void
sweet_vmmu_init(void)
{
	if (!sweet_vmmu_lock) {
		sweet_vmmu_lock = nami_kpi_mtx_alloc("sweet_vmmu");
	}
	if (!sweet_mdpmmu_lock) {
		sweet_mdpmmu_lock = nami_kpi_mtx_alloc("sweet_mdpmmu");
	}
	(void)nami_kpi_sysctl_add_proc("cam", "vmmu", NAMI_SYSCTL_RW, "I",
	    NULL, 0, sysctl_sweet_vmmu,
	    "SWEET /dev/vmmu: Venus SMMU page tables (zero-copy video buffers), 0 off, 1 on");
	int major = cdevsw_add(-1, &sweet_vmmu_cdevsw);
	if (major < 0) {
		printf("SWEET VMMU: cdevsw_add failed (%d)\n", major);
		return;
	}
	if (devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, vmu_clone, "vmmu") == NULL) {
		printf("SWEET VMMU: devfs node failed\n");
		return;
	}
	printf("SWEET VMMU: /dev/vmmu ready (major %d), kern.sweet_vmmu %d\n", major, vmu_enabled);
}


/* ---- KMV-01: kernel-internal VMMU API for sweet_venus.c (client id -2, never collides with /dev/vmmu minors) ---- */
#define VM_KERN_CLIENT  (-2)

int sweet_vmmu_k_attach(uint32_t cb, uint64_t l1);
uint32_t sweet_vmmu_k_alloc(uint32_t size, uint32_t fixed_iova, void **kva_out, uint32_t *plen_out);
uint32_t sweet_vmmu_k_map_surface(uint32_t surf_id, uint32_t *plen_out, uint32_t info[4]);
uint32_t sweet_vmmu_k_map_phys(uint64_t pa, uint32_t len, uint32_t fixed_iova);
int sweet_vmmu_k_unmap(uint32_t iova);
int sweet_vmmu_k_sync(uint64_t iova, uint64_t len, uint32_t op);
void sweet_vmmu_k_reset(const char *why);
void sweet_vmmu_k_detach(void);
void sweet_vmmu_k_status(uint32_t *maps, uint64_t *bytes, uint32_t *fsr, uint64_t *far, uint32_t *sid);

int
sweet_vmmu_k_attach(uint32_t cb, uint64_t l1)
{
	struct vmmu_attach a = { .cb = cb, .flags = 0, .l1 = l1 };
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = vmu_attach(&a);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	return err;
}

uint32_t
sweet_vmmu_k_alloc(uint32_t size, uint32_t fixed_iova, void **kva_out, uint32_t *plen_out)
{
	if (!size) {
		return 0;
	}
	uint64_t len = ((uint64_t)size + 0x3fffULL) & ~0x3fffULL;
	void *kva = NULL;
	int err = 0;
	void *pin = (void *)nami_kpi_dma_alloc_kbuf(len, &kva, &err);
	if (pin == NULL) {
		printf("SWEET VMMU: k_alloc %u B failed (%d)\n", size, err);
		return 0;
	}
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	if (vmu_cb < 0 || vmu_nents >= VM_MAPS) {
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		nami_kpi_dma_unpin((nami_dma_pin_t)pin);
		return 0;
	}
	uint64_t iova = fixed_iova;
	if (iova) {
		if ((iova & 0xfff) || iova < VM_IOVA_LO || iova >= VM_IOVA_HI || len > VM_IOVA_HI - iova ||
		    vmu_overlaps(iova, len, 0)) {
			nami_kpi_mtx_unlock(sweet_vmmu_lock);
			nami_kpi_dma_unpin((nami_dma_pin_t)pin);
			return 0;
		}
	} else if (!(iova = vmu_alloc_iova(len))) {
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		nami_kpi_dma_unpin((nami_dma_pin_t)pin);
		return 0;
	}
	err = vmu_l1_fix();
	if (!err) {
		err = vmu_set_ptes(iova, len, pin, 0);
	}
	if (err) {
		vmu_set_ptes(iova, len, NULL, 0);
		vmu_tlb_flush();
		nami_kpi_mtx_unlock(sweet_vmmu_lock);
		nami_kpi_dma_unpin((nami_dma_pin_t)pin);
		printf("SWEET VMMU: k_alloc map %llu KB at 0x%llx failed (%d)\n", len >> 10, iova, err);
		return 0;
	}
	vmu_tlb_flush();
	vmu_ents[vmu_nents++] = (struct vmu_ent){ .iova = iova, .len = len, .pin = pin, .surface = 0, .client = VM_KERN_CLIENT };
	struct vmmu_sync sy = { .iova = iova, .op = 2 };
	(void)vmu_sync(VM_KERN_CLIENT, &sy);
	vmu_bytes += len;
	vmu_fault_check(NULL);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	if (kva_out) {
		*kva_out = kva;
	}
	if (plen_out) {
		*plen_out = (uint32_t)len;
	}
	return (uint32_t)iova;
}

uint32_t
sweet_vmmu_k_map_surface(uint32_t surf_id, uint32_t *plen_out, uint32_t info[4])
{
	struct vmmu_map m;
	bzero(&m, sizeof(m));
	m.surface = surf_id;
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = vmu_map(VM_KERN_CLIENT, &m);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	if (err) {
		return 0;
	}
	if (plen_out) {
		*plen_out = (uint32_t)m.plen;
	}
	if (info) {
		memcpy(info, m.info, sizeof(m.info));
	}
	return (uint32_t)m.iova;
}

uint32_t
sweet_vmmu_k_map_phys(uint64_t pa, uint32_t len, uint32_t fixed_iova)
{
	struct vmmu_map m;
	bzero(&m, sizeof(m));
	m.addr = pa;
	m.len = len;
	m.flags = 4 | 2;
	m.iova = fixed_iova;
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = vmu_map(VM_KERN_CLIENT, &m);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	return err ? 0 : (uint32_t)m.iova;
}

int
sweet_vmmu_k_unmap(uint32_t iova)
{
	void *unpin = NULL;
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int i = vmu_find((uint64_t)iova);
	int err = 0;
	if (i < 0 || vmu_ents[i].client != VM_KERN_CLIENT) {
		err = ENOENT;
	} else {
		unpin = vmu_drop_locked((unsigned)i, true);
	}
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	if (unpin != NULL) {
		nami_kpi_dma_unpin((nami_dma_pin_t)unpin);
	}
	return err;
}

int
sweet_vmmu_k_sync(uint64_t iova, uint64_t len, uint32_t op)
{
	struct vmmu_sync s = { .iova = iova, .off = 0, .len = len, .op = op };
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = vmu_sync(VM_KERN_CLIENT, &s);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	return err;
}

void
sweet_vmmu_k_reset(const char *why)
{
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	vmu_fault_check(NULL);
	vmu_drop_client(VM_KERN_CLIENT, why ? why : "reset");
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
}

void
sweet_vmmu_k_detach(void)
{
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	vmu_fault_check(NULL);
	vmu_drop_client(VM_KERN_CLIENT, "detach");
	if (vmu_nents == 0) {
		vmu_cb = -1;
		vmu_l1 = 0;
	}
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
}

void
sweet_vmmu_k_status(uint32_t *maps, uint64_t *bytes, uint32_t *fsr, uint64_t *far, uint32_t *sid)
{
	struct vmmu_status st;
	bzero(&st, sizeof(st));
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	vmu_fault_check(&st);
	if (maps) *maps = vmu_nents;
	if (bytes) *bytes = vmu_bytes;
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	if (fsr) *fsr = st.fsr;
	if (far) *far = st.far;
	if (sid) *sid = st.sid;
}

/*
 * ---- DSP-01: MDP SMMU Bank-2 stage-1 page tables (0x15000000, SMR3 0xb40/0x402 -> CB2) ----
 *
 * ABL leaves MDP's apps_smmu bank 2 with SCTLR.M = 0 (translation off, IOVA = PA), so SSPP 32-bit
 * addresses can only read physically contiguous RAM below 4 GB. Enabling stage 1 with:
 *   - L1[2..3] (0x80000000..0xffffffff): 2 MB identity blocks (keeps splash, panel buffers, and
 *     GPU-pool scanout slots working transparently across the M 0 -> 1 switch and forever after)
 *   - L1[0] (0x10000000..0x1fffffff): 16 x 16 MB LRU-cached 4 KB page-table slots for arbitrary
 *     scattered IOSurfaces anywhere in 8 GB of XNU RAM (zero-copy 2-layer scanout).
 *
 * Register values match phone/video/smmu.c (R_TCR/R_TCR2/R_MAIR0/R_SCTLR) proven on redfin's apps_smmu.
 * CBAR/CBA2R/SMR/S2CR are left as ABL programmed them (CBAR 0x1f000, CBA2R 0x1 AArch64).
 */
#define MDP_DYN_IOVA_START  0x40000000ULL       /* DSP-06: L1[1] 1 GiB virtual IOVA window (16 x 64 MB slots) */
#define MDP_SLOTS           16u
#define MDP_SLOT_STRIDE     0x04000000ULL       /* 64 MB per slot -> 0x40000000..0x7fffffff */
#define MDP_L3_BASE_IDX     0u
#define MDP_NL3             ((MDP_SLOTS * MDP_SLOT_STRIDE) >> 21)       /* 512 L3 tables (lazy alloc) */
#define MDP_PTE_BLOCK       (VM_PTE_PAGE & ~2ULL)       /* 2 MB L2 block: attr 0 (NC), AP 01, SH 2, AF, nG, XN */
#define MDP_PTE_PAGE        (VM_PTE_PAGE | VM_PTE_RO)   /* 4 KB L3 page: read-only for MDP */
#define MDP_PTE_PAGE_RW     (VM_PTE_PAGE)               /* DSP-06: 4 KB L3 page: read-write for WB2 */
#define MDP_R_SCTLR         0x00001127u         /* M | TRE | AFE | CFRE | HUPCF | ASIDPNE; CFCFG=0 terminate */
#define MDP_R_TCR           (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)    /* 0x00803519 */
#define MDP_R_TCR2          (1u | 1u << 4 | 7u << 15)   /* 0x00038011: 36-bit PA (64 GB), 16-bit ASID, SEP 7 */
#define MDP_R_MAIR0         0xf404ff44u

struct mdp_slot_ent {
	uint32_t surf_id;
	uint64_t mem_key;
	uint64_t len;
	void    *pin;
	uint32_t refs;
	uint64_t last_use;
	bool     writable;
};

/* sweet_mdpmmu_lock declared above */
static vm_offset_t mdp_smmu;
static uint32_t mdp_psize, mdp_npage, mdp_old_sctlr;
static bool mdp_mmu_on;
static struct { vm_offset_t va; uint64_t pa; } mdp_l1, mdp_l2_dyn, mdp_l2_id2, mdp_l2_id3;
static struct { vm_offset_t va; uint64_t pa; } mdp_l3[MDP_NL3];
static vm_offset_t mdp_pool_va;
static uint64_t mdp_pool_pa;
static unsigned mdp_pool_used = 16, mdp_tables;
static struct mdp_slot_ent mdp_slots[MDP_SLOTS];
static uint64_t mdp_use_gen;
static uint32_t mdp_faults, mdp_last_fsr;
static uint64_t mdp_last_far;
static uint32_t mdp_st_hits, mdp_st_misses, mdp_st_evicts;

static inline volatile uint32_t *
mdp_reg(uint64_t off)
{
	return (volatile uint32_t *)(mdp_smmu + off);
}

/*
 * Dynamically discover the non-secure MDP SMMU context bank from apps_smmu
 * GR0 SMR/S2CR registers matching the active chip's MDP stream ID (SYS-60).
 */
static int
vmu_discover_mdp_cb(vm_offset_t smmu_base, uint32_t *smr_idx_out,
    uint32_t *sid_out, uint32_t *mask_out)
{
	if (!smmu_base) {
		return -1;
	}
	const struct nami_mdss_profile *prof = nami_mdss_profile_active(NULL);
	uint32_t sid = 0, mask = 0;
	if (!nami_mdss_resolve_mdp_stream(prof, &sid, &mask)) {
		return -1;
	}
	uint32_t id0 = *(volatile uint32_t *)(smmu_base + 0x20);
	uint32_t id1 = *(volatile uint32_t *)(smmu_base + 0x24);
	uint32_t nsmr = id0 & 0xffu;
	uint32_t ncb = id1 & 0xffu;
	if (nsmr > 128u) {
		nsmr = 128u;
	}
	if (nsmr == 0 || ncb == 0) {
		return -1;
	}
	uint32_t smrs[128];
	uint32_t s2crs[128];
	for (uint32_t i = 0; i < nsmr; i++) {
		smrs[i] = *(volatile uint32_t *)(smmu_base + 0x800 + 4ULL * i);
		s2crs[i] = *(volatile uint32_t *)(smmu_base + 0xc00 + 4ULL * i);
	}
	uint32_t smr_idx = 0;
	int cb = nami_smmu_find_cb_for_stream(smrs, s2crs, nsmr, ncb, sid, mask, &smr_idx);
	if (cb >= 0) {
		if (smr_idx_out != NULL) {
			*smr_idx_out = smr_idx;
		}
		if (sid_out != NULL) {
			*sid_out = sid;
		}
		if (mask_out != NULL) {
			*mask_out = mask;
		}
	}
	return cb;
}

static inline uint64_t
mdp_cbp(void)
{
	return (uint64_t)mdp_npage * mdp_psize + (uint64_t)(uint32_t)mdp_cb * mdp_psize;
}

static int
mdp_table(vm_offset_t *va, uint64_t *pa)
{
	if (mdp_pool_used >= 16) {
		vm_offset_t v = 0;
		if (nami_kpi_alloc_contig(&v, 0x10000, PAGE_MASK, 0,
		    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) != KERN_SUCCESS) {
			return ENOMEM;
		}
		uint64_t pa64 = nami_kpi_kvtophys(v);
		if (!pa64) {
			nami_kpi_kmem_free(v, 0x10000);
			return ENOMEM;
		}
		mdp_pool_va = v;
		mdp_pool_pa = pa64;
		nami_kpi_dcache_op(v, 0x10000, NAMI_DCACHE_CLEAN);
		mdp_pool_used = 0;
	}
	*va = mdp_pool_va + 0x1000ULL * mdp_pool_used;
	*pa = mdp_pool_pa + 0x1000ULL * mdp_pool_used;
	mdp_pool_used++;
	mdp_tables++;
	return 0;
}

static void
mdp_tlb_flush_locked(void)
{
	if (mdp_cb < 0) {
		return;
	}
	uint32_t cb = (uint32_t)mdp_cb;
	uint64_t cbp = mdp_cbp();
	__builtin_arm_dsb(0xb);
	nami_mmio_enter("mdpmmu_tlb", vmu_smmu_pa + cbp + 0x610);
	*mdp_reg(cbp + 0x610) = cb;             /* TLBIASID */
	*mdp_reg(cbp + 0x7f0) = 0;              /* TLBSYNC */
	for (int i = 0; i < 100000 && (*mdp_reg(cbp + 0x7f4) & 1); i++) {
		__builtin_arm_dsb(0xf);
	}
	nami_mmio_exit();
	if (*mdp_reg(cbp + 0x7f4) & 1) {
		printf("SWEET MDPMMU: CB%u TLBSYNC timeout\n", cb);
	}
}

static uint32_t
mdp_fault_check_locked(void)
{
	if (!mdp_smmu || mdp_cb < 0) {
		return mdp_faults;
	}
	uint32_t cb = (uint32_t)mdp_cb;
	uint64_t cbp = mdp_cbp();
	uint32_t fsr = *mdp_reg(cbp + 0x58) & 0xc00001feu;
	uint32_t fsynr0 = *mdp_reg(cbp + 0x68);
	uint64_t far = (uint64_t)*mdp_reg(cbp + 0x60) | ((uint64_t)*mdp_reg(cbp + 0x64) << 32);
	uint32_t sid = *mdp_reg(mdp_psize + 0x400 + 4ULL * cb) & 0xffff;
	if (fsr && (fsr != mdp_last_fsr || far != mdp_last_far)) {
		mdp_faults++;
		printf("SWEET MDPMMU: CB%u FAULT #%u FSR 0x%x FAR 0x%llx FSYNR0 0x%x SID 0x%x\n",
		    cb, mdp_faults, fsr, far, fsynr0, sid);
		*mdp_reg(cbp + 0x58) = fsr;
	}
	mdp_last_fsr = fsr;
	mdp_last_far = far;
	return mdp_faults;
}

static uint64_t *
mdp_pte_locked(uint64_t iova, bool alloc)
{
	if (iova < MDP_DYN_IOVA_START || iova >= MDP_DYN_IOVA_START + MDP_SLOTS * MDP_SLOT_STRIDE) {
		return NULL;
	}
	unsigned l2i = (unsigned)((iova >> 21) & 511);
	unsigned idx = l2i - (unsigned)MDP_L3_BASE_IDX;
	if (!mdp_l3[idx].va) {
		if (!alloc || mdp_table(&mdp_l3[idx].va, &mdp_l3[idx].pa) != 0) {
			return NULL;
		}
		uint64_t *l2 = (uint64_t *)mdp_l2_dyn.va;
		l2[l2i] = mdp_l3[idx].pa | VM_PTE_TABLE;
		nami_kpi_dcache_op((uint64_t)(uintptr_t)&l2[l2i], 8, NAMI_DCACHE_CLEAN);
	}
	return &((uint64_t *)mdp_l3[idx].va)[(iova >> 12) & 511];
}

static int
mdp_set_ptes_locked(uint64_t iova, uint64_t len, void *pin, bool writable)
{
	uint64_t pte_flags = writable ? MDP_PTE_PAGE_RW : MDP_PTE_PAGE;
	uint64_t o = 0;
	while (o < len) {
		uint64_t *p = mdp_pte_locked(iova + o, pin != NULL);
		uint64_t run = 0x200000ULL - ((iova + o) & 0x1fffffULL);
		if (run > len - o) {
			run = len - o;
		}
		if (p == NULL) {
			if (pin != NULL) {
				return ENOMEM;
			}
			o += run;
			continue;
		}
		for (uint64_t k = 0; k < run; k += 0x1000) {
			if (pin != NULL) {
				uint64_t pa = nami_kpi_dma_get_segment((nami_dma_pin_t)pin, o + k, NULL, NULL);
				if (!pa || (pa & 0xfff)) {
					return EFAULT;
				}
				p[k >> 12] = pa | pte_flags;
			} else {
				p[k >> 12] = 0;
			}
		}
		nami_kpi_dcache_op((uint64_t)(uintptr_t)p, (size_t)((run >> 12) * 8), NAMI_DCACHE_CLEAN);
		o += run;
	}
	return 0;
}

static void *
mdp_slot_clear_locked(uint32_t s, bool flush)
{
	if (mdp_slots[s].pin == NULL) {
		return NULL;
	}
	uint64_t iova = MDP_DYN_IOVA_START + (uint64_t)s * MDP_SLOT_STRIDE;
	mdp_set_ptes_locked(iova, mdp_slots[s].len, NULL, false);
	if (flush && mdp_mmu_on) {
		mdp_tlb_flush_locked();
	}
	void *pin = mdp_slots[s].pin;
	mdp_slots[s].pin = NULL;
	mdp_slots[s].surf_id = 0;
	mdp_slots[s].mem_key = 0;
	mdp_slots[s].len = 0;
	mdp_slots[s].refs = 0;
	mdp_slots[s].last_use = 0;
	mdp_slots[s].writable = false;
	return pin;
}

int sweet_mdpmmu_enable(void);
int
sweet_mdpmmu_enable(void)
{
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	if (mdp_mmu_on) {
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		return 0;
	}
	if (!mdp_smmu) {
		if (!nami_soc_pa(NAMI_PA_APPS_SMMU, &vmu_smmu_pa)) {
			printf("SWEET VMMU: missing apps_smmu board address for MDP, skipping\n");
			nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
			return ENODEV;
		}
		mdp_smmu = nami_kpi_io_map(vmu_smmu_pa, 0x100000, NAMI_IO_MAP_DEVICE);
		if (!mdp_smmu) {
			nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
			return ENOMEM;
		}
	}
	uint32_t id1 = *mdp_reg(0x24);
	mdp_psize = (id1 >> 31) ? 0x10000 : 0x1000;
	mdp_npage = 1u << (((id1 >> 28) & 7) + 1);
	uint32_t smr_idx = 0, mdp_sid = 0, mdp_mask = 0;
	int found_cb = vmu_discover_mdp_cb(mdp_smmu, &smr_idx, &mdp_sid, &mdp_mask);
	if (found_cb < 0) {
		printf("SWEET MDPMMU: no matching MDP SMMU context bank (soc '%s'): refused\n",
		    nami_board_soc());
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		return ENODEV;
	}
	uint32_t cb = (uint32_t)found_cb;
	if (cb >= (id1 & 0xffu) || (uint64_t)(mdp_npage + cb + 1u) * mdp_psize > 0x100000) {
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		return EINVAL;
	}
	__atomic_store_n(&mdp_cb, found_cb, __ATOMIC_RELEASE);
	uint32_t cba2r = *mdp_reg(mdp_psize + 0x800 + 4ULL * cb);
	uint32_t cbar = *mdp_reg(mdp_psize + 4ULL * cb);
	uint64_t cbp = mdp_cbp();
	uint32_t sctlr = *mdp_reg(cbp);
	if (!(cba2r & 1)) {
		printf("SWEET MDPMMU: CB%u CBA2R 0x%x not AArch64: refused\n", cb, cba2r);
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		return ENOTSUP;
	}
	if (!mdp_l1.va) {
		if (mdp_table(&mdp_l1.va, &mdp_l1.pa) != 0 ||
		    mdp_table(&mdp_l2_dyn.va, &mdp_l2_dyn.pa) != 0 ||
		    mdp_table(&mdp_l2_id2.va, &mdp_l2_id2.pa) != 0 ||
		    mdp_table(&mdp_l2_id3.va, &mdp_l2_id3.pa) != 0) {
			nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
			return ENOMEM;
		}
		uint64_t *l1 = (uint64_t *)mdp_l1.va;
		uint64_t *id2 = (uint64_t *)mdp_l2_id2.va;
		uint64_t *id3 = (uint64_t *)mdp_l2_id3.va;
		for (uint64_t i = 0; i < 512; i++) {
			id2[i] = (0x80000000ULL + (i << 21)) | MDP_PTE_BLOCK;
			id3[i] = (0xc0000000ULL + (i << 21)) | MDP_PTE_BLOCK;
		}
		l1[1] = mdp_l2_dyn.pa | VM_PTE_TABLE;
		l1[2] = mdp_l2_id2.pa | VM_PTE_TABLE;
		l1[3] = mdp_l2_id3.pa | VM_PTE_TABLE;
		nami_kpi_dcache_op(mdp_l2_id2.va, 0x1000, NAMI_DCACHE_CLEAN);
		nami_kpi_dcache_op(mdp_l2_id3.va, 0x1000, NAMI_DCACHE_CLEAN);
		nami_kpi_dcache_op(mdp_l2_dyn.va, 0x1000, NAMI_DCACHE_CLEAN);
		nami_kpi_dcache_op(mdp_l1.va, 0x1000, NAMI_DCACHE_CLEAN);
	}
	__builtin_arm_dsb(0xb);
	mdp_old_sctlr = sctlr;
	uint64_t ttbr0 = mdp_l1.pa | ((uint64_t)cb << 48);
	nami_mmio_enter("mdpmmu_en", vmu_smmu_pa + cbp);
	*mdp_reg(cbp + 0x58) = 0xffffffffu;                     /* clear FSR */
	*mdp_reg(cbp + 0x20) = (uint32_t)ttbr0;                 /* TTBR0 lo */
	*mdp_reg(cbp + 0x24) = (uint32_t)(ttbr0 >> 32);         /* TTBR0 hi */
	*mdp_reg(cbp + 0x28) = 0;                               /* TTBR1 lo */
	*mdp_reg(cbp + 0x2c) = 0;                               /* TTBR1 hi */
	*mdp_reg(cbp + 0x30) = MDP_R_TCR;
	*mdp_reg(cbp + 0x10) = MDP_R_TCR2;
	*mdp_reg(cbp + 0x38) = MDP_R_MAIR0;
	*mdp_reg(cbp + 0x3c) = 0;
	*mdp_reg(cbp + 0x610) = cb;                             /* TLBIASID */
	*mdp_reg(cbp + 0x618) = 0;                              /* TLBIALL */
	*mdp_reg(cbp + 0x7f0) = 0;                              /* TLBSYNC */
	for (int i = 0; i < 100000 && (*mdp_reg(cbp + 0x7f4) & 1); i++) {
		__builtin_arm_dsb(0xf);
	}
	__builtin_arm_dsb(0xf);
	*mdp_reg(cbp) = MDP_R_SCTLR;                            /* M = 1! */
	__builtin_arm_dsb(0xf);
	uint32_t rb_sctlr = *mdp_reg(cbp);
	uint32_t rb_tcr = *mdp_reg(cbp + 0x30);
	uint64_t rb_ttbr = (uint64_t)*mdp_reg(cbp + 0x20) | ((uint64_t)*mdp_reg(cbp + 0x24) << 32);
	uint32_t rb_fsr = *mdp_reg(cbp + 0x58);
	nami_mmio_exit();
	__atomic_store_n(&mdp_mmu_on, (rb_sctlr & 1) != 0, __ATOMIC_RELEASE);
	bool on_now = __atomic_load_n(&mdp_mmu_on, __ATOMIC_ACQUIRE);
	printf("SWEET MDPMMU: CB%u (SMR%u sid %#x mask %#x) enabled: L1 0x%llx TTBR0 0x%llx TCR 0x%x SCTLR 0x%x->0x%x CBAR 0x%x FSR 0x%x (%s)\n",
	    cb, smr_idx, mdp_sid, mdp_mask, mdp_l1.pa, rb_ttbr, rb_tcr, sctlr, rb_sctlr, cbar, rb_fsr, on_now ? "ok" : "FAILED");
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	return on_now ? 0 : EIO;
}

int sweet_mdpmmu_disable(void);
int
sweet_mdpmmu_disable(void)
{
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	if (!mdp_mmu_on || mdp_cb < 0) {
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		return 0;
	}
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].refs != 0) {
			printf("SWEET MDPMMU: disable refused: slot %u still held (refs %u, surf %u)\n",
			    i, mdp_slots[i].refs, mdp_slots[i].surf_id);
			nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
			return EBUSY;
		}
	}
	void *pins[MDP_SLOTS];
	uint32_t npins = 0;
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		void *p = mdp_slot_clear_locked(i, false);
		if (p != NULL) {
			pins[npins++] = p;
		}
	}
	uint32_t cb = (uint32_t)mdp_cb;
	uint64_t cbp = mdp_cbp();
	nami_mmio_enter("mdpmmu_dis", vmu_smmu_pa + cbp);
	*mdp_reg(cbp) = mdp_old_sctlr ? mdp_old_sctlr : 0xe0u;
	__builtin_arm_dsb(0xf);
	*mdp_reg(cbp + 0x610) = cb;
	*mdp_reg(cbp + 0x7f0) = 0;
	for (int i = 0; i < 100000 && (*mdp_reg(cbp + 0x7f4) & 1); i++) {
		__builtin_arm_dsb(0xf);
	}
	uint32_t rb = *mdp_reg(cbp);
	nami_mmio_exit();
	__atomic_store_n(&mdp_mmu_on, false, __ATOMIC_RELEASE);
	printf("SWEET MDPMMU: CB%u disabled (SCTLR 0x%x)\n", cb, rb);
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	for (uint32_t i = 0; i < npins; i++) {
		nami_kpi_dma_unpin((nami_dma_pin_t)pins[i]);
	}
	return 0;
}

bool sweet_mdpmmu_active(void);
bool
sweet_mdpmmu_active(void)
{
	return __atomic_load_n(&mdp_mmu_on, __ATOMIC_ACQUIRE);
}

void sweet_mdpmmu_status(void);
void
sweet_mdpmmu_status(void)
{
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	uint32_t used = 0, held = 0;
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].pin != NULL) {
			used++;
			if (mdp_slots[i].refs != 0) {
				held++;
			}
		}
	}
	uint32_t flt = mdp_fault_check_locked();
	uint32_t sctlr = (mdp_smmu && mdp_cb >= 0) ? *mdp_reg(mdp_cbp()) : 0;
	uint32_t fsr = (mdp_smmu && mdp_cb >= 0) ? *mdp_reg(mdp_cbp() + 0x58) : 0;
	printf("SWEET MDPMMU: %s CB%d SCTLR 0x%x FSR 0x%x | slots %u/%u (held %u) tables %u | hits %u misses %u evicts %u faults %u\n",
	    mdp_mmu_on ? "ON" : "off", mdp_cb, sctlr, fsr, used, MDP_SLOTS, held, mdp_tables,
	    mdp_st_hits, mdp_st_misses, mdp_st_evicts, flt);
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
}

static int
sweet_mdpmmu_acquire_opts(uint32_t surf_id, uint64_t mem_key, bool writable, uint32_t *iova_out, int *slot_out)
{
	if (!__atomic_load_n(&mdp_mmu_on, __ATOMIC_ACQUIRE)) {
		int e = sweet_mdpmmu_enable();
		if (e != 0) {
			return e;
		}
	}
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].pin != NULL && mdp_slots[i].surf_id == surf_id && mdp_slots[i].mem_key == mem_key) {
			uint64_t iova = MDP_DYN_IOVA_START + (uint64_t)i * MDP_SLOT_STRIDE;
			if (writable && !mdp_slots[i].writable) {
				int rc = mdp_set_ptes_locked(iova, mdp_slots[i].len, mdp_slots[i].pin, true);
				if (rc != 0) {
					nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
					return rc;
				}
				mdp_tlb_flush_locked();
				mdp_slots[i].writable = true;
			}
			mdp_slots[i].refs++;
			mdp_slots[i].last_use = ++mdp_use_gen;
			mdp_st_hits++;
			*iova_out = (uint32_t)iova;
			*slot_out = (int)i;
			nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
			return 0;
		}
	}
	/* Miss: pin outside lock (prepare() may allocate/sleep). */
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	uint64_t len = 0;
	struct nami_dma_surface_info info = { 0 };
	int err = 0;
	void *pin = (void *)nami_kpi_dma_pin_surface(surf_id, &len, &info, &err);
	if (pin == NULL) {
		return err ? err : ENOENT;
	}
	len = (len + 0xfffULL) & ~0xfffULL;
	if (len == 0 || len > MDP_SLOT_STRIDE) {
		nami_kpi_dma_unpin((nami_dma_pin_t)pin);
		return E2BIG;
	}
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	/* Re-check in case another thread mapped it while we pinned. */
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].pin != NULL && mdp_slots[i].surf_id == surf_id && mdp_slots[i].mem_key == mem_key) {
			uint64_t iova = MDP_DYN_IOVA_START + (uint64_t)i * MDP_SLOT_STRIDE;
			if (writable && !mdp_slots[i].writable) {
				int rc = mdp_set_ptes_locked(iova, mdp_slots[i].len, mdp_slots[i].pin, true);
				if (rc != 0) {
					nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
					nami_kpi_dma_unpin((nami_dma_pin_t)pin);
					return rc;
				}
				mdp_tlb_flush_locked();
				mdp_slots[i].writable = true;
			}
			mdp_slots[i].refs++;
			mdp_slots[i].last_use = ++mdp_use_gen;
			mdp_st_hits++;
			*iova_out = (uint32_t)iova;
			*slot_out = (int)i;
			nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
			nami_kpi_dma_unpin((nami_dma_pin_t)pin);
			return 0;
		}
	}
	int victim = -1;
	uint64_t best_use = ~0ULL;
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].pin == NULL) {
			victim = (int)i;
			break;
		}
		if (mdp_slots[i].refs == 0 && mdp_slots[i].last_use < best_use) {
			best_use = mdp_slots[i].last_use;
			victim = (int)i;
		}
	}
	if (victim < 0) {
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		nami_kpi_dma_unpin((nami_dma_pin_t)pin);
		return ENOSPC;
	}
	uint32_t s = (uint32_t)victim;
	uint64_t iova = MDP_DYN_IOVA_START + (uint64_t)s * MDP_SLOT_STRIDE;
	void *old_pin = NULL;
	if (mdp_slots[s].pin != NULL) {
		old_pin = mdp_slot_clear_locked(s, false);
		mdp_st_evicts++;
	}
	int rc = mdp_set_ptes_locked(iova, len, pin, writable);
	if (rc != 0) {
		mdp_set_ptes_locked(iova, len, NULL, false);
		mdp_tlb_flush_locked();
		nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
		if (old_pin != NULL) {
			nami_kpi_dma_unpin((nami_dma_pin_t)old_pin);
		}
		nami_kpi_dma_unpin((nami_dma_pin_t)pin);
		return rc;
	}
	mdp_tlb_flush_locked();
	mdp_slots[s].surf_id = surf_id;
	mdp_slots[s].mem_key = mem_key;
	mdp_slots[s].len = len;
	mdp_slots[s].pin = pin;
	mdp_slots[s].refs = 1;
	mdp_slots[s].last_use = ++mdp_use_gen;
	mdp_slots[s].writable = writable;
	mdp_st_misses++;
	*iova_out = (uint32_t)iova;
	*slot_out = (int)s;
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	if (old_pin != NULL) {
		nami_kpi_dma_unpin((nami_dma_pin_t)old_pin);
	}
	return 0;
}

int sweet_mdpmmu_acquire(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
int
sweet_mdpmmu_acquire(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out)
{
	return sweet_mdpmmu_acquire_opts(surf_id, mem_key, false, iova_out, slot_out);
}

int sweet_mdpmmu_acquire_rw(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
int
sweet_mdpmmu_acquire_rw(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out)
{
	return sweet_mdpmmu_acquire_opts(surf_id, mem_key, true, iova_out, slot_out);
}

uint32_t sweet_mdpmmu_faults(void);
uint32_t
sweet_mdpmmu_faults(void)
{
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	uint32_t f = mdp_fault_check_locked();
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	return f;
}

void sweet_mdpmmu_release(int slot);
void
sweet_mdpmmu_release(int slot)
{
	if (slot < 0 || (uint32_t)slot >= MDP_SLOTS) {
		return;
	}
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	if (mdp_slots[slot].refs > 0) {
		mdp_slots[slot].refs--;
	}
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
}

void sweet_mdpmmu_reap(bool all_idle);
void
sweet_mdpmmu_reap(bool all_idle)
{
	if (!__atomic_load_n(&mdp_mmu_on, __ATOMIC_ACQUIRE)) {
		return;
	}
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	void *pins[MDP_SLOTS];
	uint32_t npins = 0;
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].pin != NULL && mdp_slots[i].refs == 0 &&
		    (all_idle || (mdp_use_gen > mdp_slots[i].last_use + 256))) {
			void *p = mdp_slot_clear_locked(i, false);
			if (p != NULL) {
				pins[npins++] = p;
			}
		}
	}
	if (npins != 0 && mdp_mmu_on) {
		mdp_tlb_flush_locked();
	}
	mdp_fault_check_locked();
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	for (uint32_t i = 0; i < npins; i++) {
		nami_kpi_dma_unpin((nami_dma_pin_t)pins[i]);
	}
}

/* ---- SYS-70: Vendor-neutral core/nami_iommu.h domain registrations ---- */

static int
qcom_vmmu_iommu_attach(__unused void *ctx, const struct nami_iommu_attach_cfg *cfg)
{
	return sweet_vmmu_k_attach(cfg->context_id, cfg->table_pa);
}

static void
qcom_vmmu_iommu_detach(__unused void *ctx)
{
	sweet_vmmu_k_detach();
}

static void
qcom_vmmu_iommu_reset(__unused void *ctx, const char *reason)
{
	sweet_vmmu_k_reset(reason);
}

static int
qcom_vmmu_iommu_alloc_map(__unused void *ctx, uint64_t size, uint64_t fixed_iova,
    __unused uint32_t prot, void **kva_out, uint64_t *iova_out, uint64_t *mapped_len_out)
{
	if (size == 0 || size > UINT32_MAX || fixed_iova > UINT32_MAX) {
		return EINVAL;
	}
	uint32_t plen = 0;
	uint32_t iova = sweet_vmmu_k_alloc((uint32_t)size, (uint32_t)fixed_iova, kva_out, &plen);
	if (iova == 0) {
		return ENOMEM;
	}
	*iova_out = iova;
	if (mapped_len_out != NULL) {
		*mapped_len_out = plen;
	}
	return 0;
}

static int
qcom_vmmu_iommu_map_surface(__unused void *ctx, uint32_t surf_id, uint64_t fixed_iova,
    uint32_t prot, uint64_t *iova_out, uint64_t *mapped_len_out,
    struct nami_iommu_surface_info *info_out)
{
	if (fixed_iova > UINT32_MAX) {
		return EINVAL;
	}
	struct vmmu_map m;
	bzero(&m, sizeof(m));
	m.surface = surf_id;
	m.iova = fixed_iova;
	if ((prot & NAMI_IOMMU_PROT_WRITE) == 0 && (prot & NAMI_IOMMU_PROT_READ) != 0) {
		m.flags |= 1u;
	}
	if ((prot & NAMI_IOMMU_MAP_NO_SYNC) != 0) {
		m.flags |= 2u;
	}
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = vmu_map(VM_KERN_CLIENT, &m);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	if (err != 0) {
		return err;
	}
	*iova_out = m.iova;
	if (mapped_len_out != NULL) {
		*mapped_len_out = m.plen;
	}
	if (info_out != NULL) {
		info_out->width = m.info[0];
		info_out->height = m.info[1];
		info_out->bytes_per_row = m.info[2];
		info_out->pixel_format = m.info[3];
	}
	return 0;
}

static int
qcom_vmmu_iommu_map_phys(__unused void *ctx, uint64_t pa, uint64_t len, uint64_t fixed_iova,
    __unused uint32_t prot, uint64_t *iova_out)
{
	if (len == 0 || len > UINT32_MAX || fixed_iova > UINT32_MAX) {
		return EINVAL;
	}
	uint32_t iova = sweet_vmmu_k_map_phys(pa, (uint32_t)len, (uint32_t)fixed_iova);
	if (iova == 0) {
		return EIO;
	}
	*iova_out = iova;
	return 0;
}

static int
qcom_vmmu_iommu_unmap(__unused void *ctx, uint64_t iova)
{
	if (iova > UINT32_MAX) {
		return EINVAL;
	}
	return sweet_vmmu_k_unmap((uint32_t)iova);
}

static int
qcom_vmmu_iommu_sync(__unused void *ctx, uint64_t iova, uint64_t off, uint64_t len, uint32_t sync_op)
{
	struct vmmu_sync s = { .iova = iova, .off = off, .len = len, .op = sync_op };
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	int err = vmu_sync(VM_KERN_CLIENT, &s);
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	return err;
}

static int
qcom_vmmu_iommu_get_status(__unused void *ctx, struct nami_iommu_status *out)
{
	struct vmmu_status st;
	bzero(&st, sizeof(st));
	nami_kpi_mtx_lock(sweet_vmmu_lock);
	vmu_fault_check(&st);
	out->active = (vmu_cb >= 0);
	out->context_id = vmu_cb >= 0 ? (uint32_t)vmu_cb : 0u;
	out->maps = vmu_nents;
	out->tables = vmu_tables;
	out->faults = vmu_faults;
	out->mapped_bytes = vmu_bytes;
	nami_kpi_mtx_unlock(sweet_vmmu_lock);
	out->last_fsr = st.fsr;
	out->last_far = st.far;
	out->last_sid = st.sid;
	return 0;
}

static const struct nami_iommu_ops qcom_vmmu_iommu_ops = {
	NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
	.name        = "qcom-venus-vmmu",
	.attach      = qcom_vmmu_iommu_attach,
	.detach      = qcom_vmmu_iommu_detach,
	.reset       = qcom_vmmu_iommu_reset,
	.alloc_map   = qcom_vmmu_iommu_alloc_map,
	.map_surface = qcom_vmmu_iommu_map_surface,
	.map_phys    = qcom_vmmu_iommu_map_phys,
	.unmap       = qcom_vmmu_iommu_unmap,
	.sync        = qcom_vmmu_iommu_sync,
	.get_status  = qcom_vmmu_iommu_get_status,
};

static int
qcom_mdp_iommu_enable(__unused void *ctx)
{
	return sweet_mdpmmu_enable();
}

static int
qcom_mdp_iommu_disable(__unused void *ctx)
{
	return sweet_mdpmmu_disable();
}

static bool
qcom_mdp_iommu_active(__unused void *ctx)
{
	return sweet_mdpmmu_active();
}

static int
qcom_mdp_iommu_acquire_surface(__unused void *ctx, uint32_t surf_id, uint64_t mem_key,
    uint32_t prot, uint64_t *iova_out, int *slot_out)
{
	uint32_t iova32 = 0;
	int err = sweet_mdpmmu_acquire_opts(surf_id, mem_key,
	    (prot & NAMI_IOMMU_PROT_WRITE) != 0, &iova32, slot_out);
	if (err == 0) {
		*iova_out = (uint64_t)iova32;
	}
	return err;
}

static void
qcom_mdp_iommu_release_slot(__unused void *ctx, int slot)
{
	sweet_mdpmmu_release(slot);
}

static void
qcom_mdp_iommu_reap(__unused void *ctx, bool all_idle)
{
	sweet_mdpmmu_reap(all_idle);
}

static int
qcom_mdp_iommu_get_status(__unused void *ctx, struct nami_iommu_status *out)
{
	nami_kpi_mtx_lock(sweet_mdpmmu_lock);
	uint32_t used = 0;
	uint64_t bytes = 0;
	for (uint32_t i = 0; i < MDP_SLOTS; i++) {
		if (mdp_slots[i].pin != NULL) {
			used++;
			bytes += mdp_slots[i].len;
		}
	}
	uint32_t flt = mdp_fault_check_locked();
	out->active = mdp_mmu_on;
	out->context_id = mdp_cb >= 0 ? (uint32_t)mdp_cb : 0u;
	out->maps = used;
	out->tables = mdp_tables;
	out->faults = flt;
	out->last_fsr = mdp_last_fsr;
	out->last_far = mdp_last_far;
	out->mapped_bytes = bytes;
	nami_kpi_mtx_unlock(sweet_mdpmmu_lock);
	return 0;
}

static void
qcom_mdp_iommu_log_status(__unused void *ctx)
{
	sweet_mdpmmu_status();
}

static const struct nami_iommu_ops qcom_mdp_iommu_ops = {
	NAMI_OPS_INIT(NAMI_IOMMU_OPS_ABI_VERSION, struct nami_iommu_ops),
	.name            = "qcom-mdss-mdp",
	.enable          = qcom_mdp_iommu_enable,
	.disable         = qcom_mdp_iommu_disable,
	.active          = qcom_mdp_iommu_active,
	.acquire_surface = qcom_mdp_iommu_acquire_surface,
	.release_slot    = qcom_mdp_iommu_release_slot,
	.reap            = qcom_mdp_iommu_reap,
	.get_status      = qcom_mdp_iommu_get_status,
	.log_status      = qcom_mdp_iommu_log_status,
};

static void
qcom_iommu_register_domains(void)
{
	if (!sweet_vmmu_lock) {
		sweet_vmmu_lock = nami_kpi_mtx_alloc("sweet_vmmu");
	}
	if (!sweet_mdpmmu_lock) {
		sweet_mdpmmu_lock = nami_kpi_mtx_alloc("sweet_mdpmmu");
	}
	uint64_t smmu_pa = 0;
	if (!nami_soc_pa(NAMI_PA_APPS_SMMU, &smmu_pa) || smmu_pa == 0) {
		nami_iface_decline("nami_iommu_ops", "no-apps-smmu");
		return;
	}
	(void)nami_iommu_register_domain(&qcom_vmmu_iommu_ops, NULL,
	    NAMI_IOMMU_DOMAIN_VIDEO, "qcom-venus-vmmu", smmu_pa, 0u);
	(void)nami_iommu_register_domain(&qcom_mdp_iommu_ops, NULL,
	    NAMI_IOMMU_DOMAIN_DISPLAY, "qcom-mdss-mdp", smmu_pa, 0u);
}

#include "nami_startup.h"
NAMI_STARTUP_ENTRY(15, "qcom-iommu", qcom_iommu_register_domains);
NAMI_STARTUP_ENTRY(210, "vmmu", sweet_vmmu_init);
#endif /* ARM64_BOARD_CONFIG_NAMI */

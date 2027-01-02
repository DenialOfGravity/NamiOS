/*
 * NamiOS kernel KPI bridge for drivers (AGENTS.md "Keep layers separable"; SYS-12, SYS-43).
 *
 * Every function here is a real (non-inline) wrapper around an internal Apple XNU symbol
 * that is absent from xnu/src/config/*.exports, with the reason documented beside it.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/select.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <net/dlil.h>
#include <net/if.h>
#include <net/kpi_protocol.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <arm/cpu_number.h>
#include <arm/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_shared_region.h>
#include <vm/vm_shared_region_xnu.h>
#include <kern/processor.h>
#include <libkern/crypto/aes.h>
#include <os/atomic_private.h>
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_pmem.h"
#include "nami_startup.h"
#include "nami_sysctl.h"
#include "nami_kpi.h"

extern unsigned panic_active(void);
extern kern_return_t clear_wait(thread_t thread, wait_result_t result);
extern struct processor *thread_bind(struct processor *processor);
extern vm_offset_t io_map(vm_offset_t phys_addr, vm_size_t size, unsigned int flags,
    vm_prot_t prot, bool unmappable);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern vm_map_address_t phystokv(uint64_t pa);
extern boolean_t pmap_valid_address(uint64_t pa);
extern uint64_t ml_get_hwclock(void);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread);
extern kern_return_t vm_shared_region_start_address(vm_shared_region_t, mach_vm_offset_t *);
extern int get_preemption_level(void);
struct sync_args;
extern int sync(proc_t p, struct sync_args *uap, int32_t *retval);

/* GICv3 IRQ backend in osfmk/platform/nami/nami_gic_spi.c */
extern int  nami_gic_irq_attach(uint32_t intid, uint32_t flags, void (*fn)(void *arg), void *arg);
extern int  nami_gic_irq_detach(uint32_t intid);
extern void nami_gic_irq_set_mask(uint32_t intid, bool masked);
extern int  nami_gic_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any);

/* GICv3 ITS/LPI backend in osfmk/platform/nami/nami_gic_its.c (SYS-50) */
extern void nami_gic_its_init(void);
extern bool nami_gic_its_available(void);
extern int  nami_gic_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
                uint32_t count, struct nami_msi_msg *out_msgs);
extern void nami_gic_its_free_msi(uint32_t its_phandle, uint32_t device_id,
                uint32_t count, const struct nami_msi_msg *msgs);
extern int  nami_gic_its_msi_attach(uint32_t intid, void (*handler)(void *arg), void *arg);
extern int  nami_gic_its_msi_detach(uint32_t intid);
extern void nami_gic_its_msi_set_mask(uint32_t intid, bool masked);

/*
 * nami_kpi_abi_version: runtime ABI handshake for separately-compiled drop-in
 * kexts to verify compatibility with the core/nami_kpi bridge (SYS-23).
 */
uint32_t
nami_kpi_abi_version(void)
{
	return NAMI_KPI_ABI_VERSION;
}

/*
 * clear_wait: assert_wait* and thread_block are exported in Mach.exports, but clear_wait
 * is not. Lockless IRQ/event wait loops in drivers must cancel a prepared wait when the
 * wakeup flag raced ahead of thread_block().
 */
kern_return_t
nami_kpi_clear_wait(thread_t thread, wait_result_t result)
{
	return clear_wait(thread, result);
}

/*
 * kernel_thread_start_priority: kernel_thread_start is exported, but real-time vsync,
 * audio, UFS/USB DMA, and haptic threads require explicit scheduling priority.
 */
kern_return_t
nami_kpi_kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread)
{
	return kernel_thread_start_priority(continuation, parameter, priority, new_thread);
}

/*
 * thread_bind: not in Mach.exports; display vsync/present threads bind to a specific core
 * when requested by display diagnostics/tuning.
 */
struct processor *
nami_kpi_thread_bind(struct processor *processor)
{
	return thread_bind(processor);
}

/*
 * nami_kpi_thread_bind_cpu: portable CPU affinity wrapper (SYS-69).
 * cpu_to_processor() is in Private.exports and unavailable to portable kexts; pass
 * cpu >= 0 to bind to a logical CPU or cpu < 0 to unbind.
 */
kern_return_t
nami_kpi_thread_bind_cpu(int cpu)
{
	if (cpu < 0) {
		(void)thread_bind(PROCESSOR_NULL);
		return KERN_SUCCESS;
	}
	if (cpu > ml_get_max_cpu_number()) {
		return KERN_INVALID_ARGUMENT;
	}
	processor_t proc = cpu_to_processor(cpu);
	if (proc == PROCESSOR_NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	(void)thread_bind(proc);
	return KERN_SUCCESS;
}

/*
 * nami_kpi_cpu_xcall: portable synchronous cross-CPU broadcast call (SYS-69).
 * cpu_broadcast_xcall() is in Private.arm64.exports; portable kexts call this wrapper.
 */
unsigned int
nami_kpi_cpu_xcall(bool include_self, nami_xcall_fn_t fn, void *arg)
{
	if (fn == NULL) {
		return 0;
	}
	return cpu_broadcast_xcall_simple(include_self ? TRUE : FALSE, fn, arg);
}

/*
 * nami_kpi_kmem_alloc / nami_kpi_kmem_free / nami_kpi_alloc_contig: portable wired VM
 * and physically contiguous DMA page allocation (SYS-69).
 * Replaces Unsupported.exports kmem_alloc_external()/kmem_free_external() + kernel_map
 * and BSD_KERNEL_PRIVATE nami_kpi_kmem_alloc_contig().
 */
kern_return_t
nami_kpi_kmem_alloc(vm_offset_t *addrp, vm_size_t size, uint32_t flags)
{
	if (addrp == NULL || size == 0) {
		return KERN_INVALID_ARGUMENT;
	}
	kma_flags_t kma = KMA_NONE;
	if ((flags & NAMI_KMEM_ZERO) != 0) {
		kma |= KMA_ZERO;
	}
	if ((flags & NAMI_KMEM_DATA) != 0) {
		kma |= KMA_DATA;
	}
	if ((flags & NAMI_KMEM_NOPAGEWAIT) != 0) {
		kma |= KMA_NOPAGEWAIT;
	}
	return kmem_alloc(kernel_map, addrp, size, kma, VM_KERN_MEMORY_IOKIT);
}

void
nami_kpi_kmem_free(vm_offset_t addr, vm_size_t size)
{
	if (addr == 0 || size == 0) {
		return;
	}
	kmem_free(kernel_map, trunc_page(addr), size);
}

kern_return_t
nami_kpi_alloc_contig(vm_offset_t *addrp, vm_size_t size,
    vm_offset_t align_mask, uint64_t max_phys_addr, uint32_t flags)
{
	if (addrp == NULL || size == 0) {
		return KERN_INVALID_ARGUMENT;
	}
	vm_offset_t va_mask = align_mask > PAGE_MASK ? align_mask : PAGE_MASK;
	ppnum_t pnum_mask = align_mask > PAGE_MASK ? (ppnum_t)(align_mask >> PAGE_SHIFT) : 0;
	ppnum_t max_pnum = 0;
	if (max_phys_addr != 0) {
		max_pnum = (ppnum_t)(max_phys_addr >> PAGE_SHIFT);
	} else if ((flags & NAMI_CONTIG_32BIT) != 0) {
		max_pnum = (ppnum_t)(0x100000000ULL >> PAGE_SHIFT);
	}
	kma_flags_t kma = KMA_NONE;
	if ((flags & NAMI_CONTIG_ZERO) != 0) {
		kma |= KMA_ZERO;
	}
	if ((flags & NAMI_CONTIG_DATA) != 0) {
		kma |= KMA_DATA;
	}
	if ((flags & NAMI_CONTIG_NOPAGEWAIT) != 0) {
		kma |= KMA_NOPAGEWAIT;
	}
	return kmem_alloc_contig(kernel_map, addrp, size, va_mask, max_pnum, pnum_mask,
	    kma, VM_KERN_MEMORY_IOKIT);
}

/*
 * nami_kpi_alloc / nami_kpi_alloc_nowait / nami_kpi_free: portable C heap allocator
 * backed by KHEAP_DEFAULT so portable kexts never pull private kalloc_type / kalloc_data
 * / IOMalloc_internal FROM_MACROS symbols (SYS-69).
 */
void *
nami_kpi_alloc(size_t size)
{
	if (size == 0) {
		return NULL;
	}
	return kheap_alloc(KHEAP_DEFAULT, size, Z_WAITOK | Z_ZERO);
}

void *
nami_kpi_alloc_nowait(size_t size)
{
	if (size == 0) {
		return NULL;
	}
	return kheap_alloc(KHEAP_DEFAULT, size, Z_NOWAIT | Z_ZERO);
}

void
nami_kpi_free(void *ptr, size_t size)
{
	if (ptr == NULL || size == 0) {
		return;
	}
	kheap_free(KHEAP_DEFAULT, ptr, size);
}

/*
 * Portable mutex, rwlock, and spinlock wrappers backed by a core lock group so
 * portable kexts never expand LCK_GRP_DECLARE / LCK_*_DECLARE FROM_MACROS (SYS-69).
 */
static LCK_GRP_DECLARE(g_nami_kpi_lck_grp, "nami_kpi");

nami_kpi_mtx_t
nami_kpi_mtx_alloc(const char *name)
{
	(void)name;
	return (nami_kpi_mtx_t)lck_mtx_alloc_init(&g_nami_kpi_lck_grp, LCK_ATTR_NULL);
}

void
nami_kpi_mtx_free(nami_kpi_mtx_t mtx)
{
	if (mtx != NULL) {
		lck_mtx_free((lck_mtx_t *)mtx, &g_nami_kpi_lck_grp);
	}
}

void
nami_kpi_mtx_lock(nami_kpi_mtx_t mtx)
{
	if (mtx != NULL) {
		lck_mtx_lock((lck_mtx_t *)mtx);
	}
}

bool
nami_kpi_mtx_trylock(nami_kpi_mtx_t mtx)
{
	if (mtx == NULL) {
		return false;
	}
	return lck_mtx_try_lock((lck_mtx_t *)mtx) != FALSE;
}

void
nami_kpi_mtx_unlock(nami_kpi_mtx_t mtx)
{
	if (mtx != NULL) {
		lck_mtx_unlock((lck_mtx_t *)mtx);
	}
}

/*
 * nami_kpi_mtx_sleep / nami_kpi_mtx_sleep_deadline: sleep atomically releasing
 * an opaque nami_kpi_mtx_t and re-acquiring it on wakeup (SYS-82). Portable kexts
 * cannot pass an opaque nami_kpi_mtx_t directly to lck_mtx_sleep*().
 */
wait_result_t
nami_kpi_mtx_sleep(nami_kpi_mtx_t mtx, void *event, int interruptible)
{
	if (mtx == NULL) {
		return THREAD_AWAKENED;
	}
	return lck_mtx_sleep((lck_mtx_t *)mtx, LCK_SLEEP_DEFAULT, (event_t)event,
	    (wait_interrupt_t)interruptible);
}

wait_result_t
nami_kpi_mtx_sleep_deadline(nami_kpi_mtx_t mtx, void *event,
    int interruptible, uint64_t deadline)
{
	if (mtx == NULL) {
		return THREAD_AWAKENED;
	}
	return lck_mtx_sleep_deadline((lck_mtx_t *)mtx, LCK_SLEEP_DEFAULT,
	    (event_t)event, (wait_interrupt_t)interruptible, deadline);
}

nami_kpi_rw_t
nami_kpi_rw_alloc(const char *name)
{
	(void)name;
	return (nami_kpi_rw_t)lck_rw_alloc_init(&g_nami_kpi_lck_grp, LCK_ATTR_NULL);
}

void
nami_kpi_rw_free(nami_kpi_rw_t rw)
{
	if (rw != NULL) {
		lck_rw_free((lck_rw_t *)rw, &g_nami_kpi_lck_grp);
	}
}

void
nami_kpi_rw_lock_shared(nami_kpi_rw_t rw)
{
	if (rw != NULL) {
		lck_rw_lock_shared((lck_rw_t *)rw);
	}
}

void
nami_kpi_rw_lock_exclusive(nami_kpi_rw_t rw)
{
	if (rw != NULL) {
		lck_rw_lock_exclusive((lck_rw_t *)rw);
	}
}

void
nami_kpi_rw_unlock_shared(nami_kpi_rw_t rw)
{
	if (rw != NULL) {
		lck_rw_unlock_shared((lck_rw_t *)rw);
	}
}

void
nami_kpi_rw_unlock_exclusive(nami_kpi_rw_t rw)
{
	if (rw != NULL) {
		lck_rw_unlock_exclusive((lck_rw_t *)rw);
	}
}

nami_kpi_spin_t
nami_kpi_spin_alloc(const char *name)
{
	(void)name;
	return (nami_kpi_spin_t)lck_spin_alloc_init(&g_nami_kpi_lck_grp, LCK_ATTR_NULL);
}

void
nami_kpi_spin_free(nami_kpi_spin_t spin)
{
	if (spin != NULL) {
		lck_spin_free((lck_spin_t *)spin, &g_nami_kpi_lck_grp);
	}
}

void
nami_kpi_spin_lock(nami_kpi_spin_t spin)
{
	if (spin != NULL) {
		lck_spin_lock((lck_spin_t *)spin);
	}
}

bool
nami_kpi_spin_trylock(nami_kpi_spin_t spin)
{
	if (spin == NULL) {
		return false;
	}
	return lck_spin_try_lock((lck_spin_t *)spin) != FALSE;
}

void
nami_kpi_spin_unlock(nami_kpi_spin_t spin)
{
	if (spin != NULL) {
		lck_spin_unlock((lck_spin_t *)spin);
	}
}

/*
 * vfs_context_kernel: in Private.exports (not BSDKernel.exports), while vnode_open /
 * vn_rdwr / vnode_getattr / vnode_setattr are public; portable firmware loaders call this.
 */
vfs_context_t
nami_kpi_vfs_context_kernel(void)
{
	return vfs_context_kernel();
}

/*
 * nami_kpi_rootfs_ready: checks whether rootvnode has been mounted without
 * requiring portable kexts to include private <sys/vnode_internal.h> (SYS-82).
 */
bool
nami_kpi_rootfs_ready(void)
{
	return rootvnode != NULLVP;
}

/*
 * nami_kpi_panic_active: panic_active() is in Private.exports (not Mach.exports);
 * portable bus/SCM drivers query panic state to avoid sleeping on mutexes during panic (SYS-82).
 */
bool
nami_kpi_panic_active(void)
{
	return panic_active() != 0u;
}

/*
 * nami_kpi_strnstr: strnstr() is in Private.exports and public BSDKernel.exports
 * omits strstr()/strnstr(); portable drivers use this bounded substring search (SYS-82).
 */
char *
nami_kpi_strnstr(const char *s, const char *find, size_t slen)
{
	if (s == NULL || find == NULL) {
		return NULL;
	}
	return strnstr(s, find, slen);
}

/*
 * cdevsw_setkqueueok: in Private.exports (not BSDKernel.exports), while cdevsw_add
 * is public; portable character device drivers (e.g. /dev/qrtr in QcomIPC) enable
 * kqueue/kevent readiness via this wrapper (SYS-83).
 */
int
nami_kpi_cdevsw_setkqueueok(int maj, const struct cdevsw *csw, int extra_flags)
{
	return cdevsw_setkqueueok(maj, csw, extra_flags);
}

/*
 * nami_kpi_selinfo_alloc / nami_kpi_selinfo_free: selrecord()/selwakeup()/selthreadclear()
 * are in BSDKernel.exports, but struct selinfo layout is KERNEL_PRIVATE (SYS-83).
 */
struct selinfo *
nami_kpi_selinfo_alloc(void)
{
	return kalloc_type(struct selinfo, Z_WAITOK | Z_ZERO);
}

void
nami_kpi_selinfo_free(struct selinfo *si)
{
	if (si != NULL) {
		selthreadclear(si);
		kfree_type(struct selinfo, si);
	}
}

/*
 * nami_kpi_aes128_cbc_decrypt: aes_decrypt_key128() and aes_decrypt_cbc() live in
 * Unsupported.exports; portable Wi-Fi drivers (WPA2 RFC 3394 GTK unwrap) call this
 * thin wrapper instead (SYS-83). Passing iv == NULL uses a zero IV (single-block ECB).
 */
int
nami_kpi_aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t blocks)
{
	if (key == NULL || in == NULL || out == NULL || blocks == 0 || blocks > UINT32_MAX) {
		return EINVAL;
	}
	aes_decrypt_ctx dk[1];
	int rc = aes_decrypt_key128(key, dk);
	if (rc == 0) {
		rc = aes_decrypt_cbc(in, iv, (unsigned int)blocks, out, dk);
	}
	memset(dk, 0, sizeof(dk));
	return rc;
}

/*
 * nami_kpi_io_map / nami_kpi_io_unmap: consolidated multi-SoC MMIO and carveout mapping
 * (SYS-43). Apple only exports permanent Device-nGnRnE ml_io_map; drivers need explicit
 * memory attributes (Device/WCOMB/Posted/Cached/GRE), read-only protection, and unmappable
 * mappings for temporary firmware/carveout windows.
 */
vm_offset_t
nami_kpi_io_map(uint64_t phys_addr, vm_size_t size, uint32_t flags)
{
	unsigned int wimg;
	switch (flags & NAMI_IO_MAP_ATTR_MASK) {
	case NAMI_IO_MAP_DEVICE:
		wimg = VM_WIMG_IO;
		break;
	case NAMI_IO_MAP_WCOMB:
		wimg = VM_WIMG_WCOMB;
		break;
	case NAMI_IO_MAP_POSTED:
		wimg = VM_WIMG_POSTED;
		break;
	case NAMI_IO_MAP_CACHED:
		wimg = VM_WIMG_DEFAULT;
		break;
	case NAMI_IO_MAP_GRE:
		wimg = VM_WIMG_POSTED_COMBINED_REORDERED;
		break;
	default:
		return 0;
	}
	vm_prot_t prot = (flags & NAMI_IO_MAP_READONLY) != 0 ? VM_PROT_READ : VM_PROT_DEFAULT;
	bool unmappable = (flags & NAMI_IO_MAP_PERMANENT) == 0;
	return io_map((vm_offset_t)phys_addr, size, wimg, prot, unmappable);
}

/*
 * io_map() maps whole pages, [trunc_page(pa), +round_page(size + offset)), and returns the
 * address at pa's offset in the first one. ml_io_unmap() passes what it gets to pmap_remove
 * and kmem_free as is, so give it the pages back (SYS-59). Only for mappings without
 * NAMI_IO_MAP_PERMANENT, made after the VM is up: see nami_kpi.h.
 */
void
nami_kpi_io_unmap(vm_offset_t addr, vm_size_t size)
{
	if (addr == 0 || size == 0) {
		return;
	}
	vm_offset_t start_offset = addr - trunc_page(addr);
	ml_io_unmap(trunc_page(addr), round_page(size + start_offset));
}

/*
 * kvtophys / phystokv / pmap_valid_address: not in Mach.exports; DMA/GPU/SMMU drivers
 * translate kernel VAs to physical addresses and distinguish managed XNU RAM from
 * unmanaged carveouts before dereferencing the physmap.
 */
uint64_t
nami_kpi_kvtophys(vm_offset_t va)
{
	return kvtophys(va);
}

vm_offset_t
nami_kpi_phystokv(uint64_t pa)
{
	return (vm_offset_t)phystokv(pa);
}

boolean_t
nami_kpi_pmap_valid_address(uint64_t pa)
{
	return pmap_valid_address(pa);
}

/*
 * nami_kpi_dcache_op: consolidated multi-SoC cache maintenance (SYS-43).
 * Replaces 4 separate dcache wrappers with bounded 256 MiB chunking so XNU's
 * unsigned count never truncates size_t len, and supports hardware-coherent
 * DMA masters (ACE-Lite/CCI/CMN) via NAMI_DCACHE_DMA_COHERENT.
 */
#define NAMI_DCACHE_MAX_CHUNK (256ULL << 20)

void
nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags)
{
	if (len == 0) {
		return;
	}
	uint32_t op = flags & NAMI_DCACHE_OP_MASK;
	if ((flags & NAMI_DCACHE_DMA_COHERENT) != 0) {
		/*
		 * No data maintenance, only ordering against the device. A bus master is not one
		 * of the CPUs, so it need not be in their Inner Shareable domain; the Arm ARM
		 * (DDI 0487, "Data Memory Barrier") orders accesses only for observers in the
		 * barrier's shareability domain, so DMB ISH may not reach it. DMB OSH takes in the
		 * Outer Shareable domain (the inner one included), in both directions, and also
		 * orders against the Device-memory doorbell write that follows.
		 */
		__builtin_arm_dmb(DMB_OSH);
		if (op != NAMI_DCACHE_ICACHE_INV) {
			return;
		}
		/*
		 * Coherent DMA says nothing about instruction fetch: the I-cache still holds the
		 * old code, and new lines may sit dirty in a D-cache above the point of
		 * unification. Fall through to clean to PoU and invalidate.
		 */
	}
	bool is_phys = (flags & NAMI_DCACHE_PHYS) != 0;
	bool is_pou = (flags & NAMI_DCACHE_POU) != 0;
	bool is_force = (flags & NAMI_DCACHE_FORCE) != 0;

	uint64_t cur = addr;
	size_t rem = len;
	while (rem > 0) {
		size_t chunk = rem > NAMI_DCACHE_MAX_CHUNK ? (size_t)NAMI_DCACHE_MAX_CHUNK : rem;
		if (op == NAMI_DCACHE_ICACHE_INV) {
			if (is_phys) {
				size_t pchunk = (size_t)(PAGE_SIZE - (cur & PAGE_MASK));
				if (pchunk > chunk) {
					pchunk = chunk;
				}
				/* InvalidatePoU_IcacheRegion cleans D-cache to PoU before IC IVAU. */
				InvalidatePoU_IcacheRegion((vm_offset_t)phystokv(cur), pchunk);
				chunk = pchunk;
			} else {
				InvalidatePoU_IcacheRegion((vm_offset_t)cur, chunk);
			}
		} else if (op == NAMI_DCACHE_CLEAN) {
			if (is_phys) {
				if (is_pou || is_force) {
					size_t pchunk = (size_t)(PAGE_SIZE - (cur & PAGE_MASK));
					if (pchunk > chunk) {
						pchunk = chunk;
					}
					vm_offset_t va = (vm_offset_t)phystokv(cur);
					if (is_pou) {
						CleanPoU_DcacheRegion(va, pchunk);
					} else {
						CleanPoC_DcacheRegion_Force(va, pchunk);
					}
					chunk = pchunk;
				} else {
					clean_dcache64((addr64_t)cur, (unsigned)chunk, TRUE);
				}
			} else if (is_pou) {
				CleanPoU_DcacheRegion((vm_offset_t)cur, chunk);
			} else if (is_force) {
				CleanPoC_DcacheRegion_Force((vm_offset_t)cur, chunk);
			} else {
				CleanPoC_DcacheRegion((vm_offset_t)cur, chunk);
			}
		} else {
			/*
			 * NAMI_DCACHE_FLUSH or NAMI_DCACHE_INVALIDATE:
			 * Backed by DC CIVAC (clean+invalidate to PoC) so unaligned edge lines
			 * never discard adjacent dirty kernel data.
			 */
			if (is_phys) {
				flush_dcache64((addr64_t)cur, (unsigned)chunk, TRUE);
			} else {
				FlushPoC_DcacheRegion((vm_offset_t)cur, chunk);
			}
		}
		cur += chunk;
		rem -= chunk;
	}
}

/*
 * nami_kpi_smccc_call: generic ARM SMCCC v1.1+ call (SYS-43).
 * Auto-selects HVC #0 vs SMC #0 from FDT /psci method unless overridden.
 * Contains zero vendor retry loops (safe on Exynos/Tensor/MediaTek/pKVM/GenieZone).
 */
void
nami_kpi_smccc_call(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint32_t flags, struct nami_smccc_res *res)
{
	bool use_hvc = false;
	switch (flags & NAMI_SMCCC_CONDUIT_MASK) {
	case NAMI_SMCCC_CONDUIT_HVC:
		use_hvc = true;
		break;
	case NAMI_SMCCC_CONDUIT_SMC:
		use_hvc = false;
		break;
	case NAMI_SMCCC_CONDUIT_AUTO:
	default:
		use_hvc = nami_fdt_psci_is_hvc();
		break;
	}

	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;
	register uint64_t x5 __asm__("x5") = a5;
	register uint64_t x6 __asm__("x6") = a6;
	register uint64_t x7 __asm__("x7") = a7;

	if (use_hvc) {
		__asm__ volatile ("hvc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	} else {
		__asm__ volatile ("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	}

	if (res != NULL) {
		res->a0 = x0;
		res->a1 = x1;
		res->a2 = x2;
		res->a3 = x3;
		res->a4 = x4;
		res->a5 = x5;
		res->a6 = x6;
		res->a7 = x7;
	}
}

/*
 * Vendor SCM/TEE hook registration for /dev/pmem PMEM_SMC.
 */
static const struct nami_scm_ops * _Atomic g_nami_scm_ops;

int
nami_scm_register(const struct nami_scm_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_scm_ops", ops, NAMI_SCM_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&g_nami_scm_ops, ops, release);
	return 0;
}

void
nami_scm_dispatch(uint64_t x[8])
{
	const struct nami_scm_ops *ops = os_atomic_load(&g_nami_scm_ops, acquire);
	if (ops != NULL && ops->call != NULL) {
		ops->call(x);
		return;
	}
	struct nami_smccc_res res;
	nami_kpi_smccc_call(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7],
	    NAMI_SMCCC_CONDUIT_AUTO, &res);
	/* All eight: unused ones come back as they went in (SMCCC 1.1) or as the callee's results. */
	x[0] = res.a0;
	x[1] = res.a1;
	x[2] = res.a2;
	x[3] = res.a3;
	x[4] = res.a4;
	x[5] = res.a5;
	x[6] = res.a6;
	x[7] = res.a7;
}

/*
 * Multi-SoC interrupt controller KPIs (SYS-43): delegate to osfmk/platform/nami/nami_gic_spi.c.
 */
int
nami_kpi_irq_attach(uint32_t intid, uint32_t flags, nami_irq_handler_t handler, void *arg)
{
	return nami_gic_irq_attach(intid, flags, handler, arg);
}

int
nami_kpi_irq_detach(uint32_t intid)
{
	return nami_gic_irq_detach(intid);
}

void
nami_kpi_irq_set_mask(uint32_t intid, bool masked)
{
	nami_gic_irq_set_mask(intid, masked);
}

int
nami_kpi_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any)
{
	return nami_gic_irq_set_affinity(intid, mpidr_or_any);
}

/*
 * GICv3 ITS / MSI-LPI KPIs (SYS-50): delegate to osfmk/platform/nami/nami_gic_its.c.
 */
static int g_nami_its_ready_sysctl;

static void
nami_kpi_its_startup(void)
{
	nami_gic_its_init();
	g_nami_its_ready_sysctl = nami_gic_its_available() ? 1 : 0;
}
NAMI_STARTUP_ENTRY(4, "gic-its", nami_kpi_its_startup);

SYSCTL_INT(_nami_board, OID_AUTO, its_ready, CTLFLAG_RD | CTLFLAG_LOCKED,
    &g_nami_its_ready_sysctl, 0, "GICv3 ITS LPI controller initialized (1=ready, 0=absent)");

bool
nami_kpi_its_available(void)
{
	return nami_gic_its_available();
}

int
nami_kpi_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
    uint32_t count, struct nami_msi_msg *out_msgs)
{
	return nami_gic_its_alloc_msi(its_phandle, device_id, count, out_msgs);
}

void
nami_kpi_its_free_msi(uint32_t its_phandle, uint32_t device_id,
    uint32_t count, const struct nami_msi_msg *msgs)
{
	nami_gic_its_free_msi(its_phandle, device_id, count, msgs);
}

int
nami_kpi_its_msi_attach(uint32_t intid, nami_irq_handler_t handler, void *arg)
{
	return nami_gic_its_msi_attach(intid, handler, arg);
}

int
nami_kpi_its_msi_detach(uint32_t intid)
{
	return nami_gic_its_msi_detach(intid);
}

void
nami_kpi_its_msi_set_mask(uint32_t intid, bool masked)
{
	nami_gic_its_msi_set_mask(intid, masked);
}

/*
 * PE_current_console: not in config/*.exports; display driver queries boot console
 * geometry handed off by the bootloader.
 */
int
nami_kpi_pe_current_console(struct PE_Video *info)
{
	return PE_current_console(info);
}

/*
 * ml_get_hwclock: not in Mach.exports; RTC alarm self-test in periph/nami_keys.c
 * schedules wake deadlines compared directly against raw ml_get_hwclock() in
 * osfmk/platform/nami/nami_power.c (mach_continuous_time() uses a shifted epoch).
 */
uint64_t
nami_kpi_hwclock(void)
{
	return ml_get_hwclock();
}

/*
 * nami_kpi_sleep_ms / nami_kpi_delay_us: delay_for_interval() and delay() are in
 * Unsupported.exports and IOSleep/IODelay require C++ <IOKit/IOLib.h>; portable C
 * kexts use these two wrappers instead (SYS-61).
 */
void
nami_kpi_sleep_ms(uint32_t ms)
{
	if (ms != 0) {
		delay_for_interval(ms, NSEC_PER_MSEC);
	}
}

/*
 * Background timer-coalesced sleep: assert_wait_deadline_with_leeway() is in
 * Private.exports, so portable polling threads use this wrapper (SYS-69).
 */
void
nami_kpi_sleep_leeway_ms(uint32_t ms, uint32_t leeway_ms)
{
	static int sleep_leeway_chan;
	if (ms == 0) {
		return;
	}
	uint64_t deadline = 0, leeway = 0;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	nanoseconds_to_absolutetime((uint64_t)leeway_ms * NSEC_PER_MSEC, &leeway);
	(void)assert_wait_deadline_with_leeway(&sleep_leeway_chan, THREAD_UNINT,
	    TIMEOUT_URGENCY_SYS_BACKGROUND, deadline, leeway);
	thread_block(THREAD_CONTINUE_NULL);
}

void
nami_kpi_delay_us(uint32_t us)
{
	if (us != 0) {
		delay((int)us);
	}
}

/*
 * sysctl_io_number / sysctl_io_string: not in BSDKernel.exports; driver SYSCTL_PROC
 * handlers need bounded copy-in/out with a `changed` indicator.
 */
int
nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue,
    size_t valueSize, void *pValue, int *changed)
{
	return sysctl_io_number(req, bigValue, valueSize, pValue, changed);
}

int
nami_kpi_sysctl_io_string(struct sysctl_req *req, char *pValue,
    size_t valueSize, int trunc, int *changed)
{
	return sysctl_io_string(req, pValue, valueSize, trunc, changed);
}

/*
 * Dynamic portable sysctl registration under `nami.<subsys>.<name>` (SYS-69).
 * Allocates struct sysctl_oid inside core/ so portable kexts never pull
 * _sysctl_register_oid_early (FROM_MACROS) or embed XNU struct sysctl_oid layout.
 */
static struct sysctl_oid_list *
nami_kpi_sysctl_parent(const char *subsys)
{
	if (subsys == NULL) {
		return NULL;
	}
	if (strcmp(subsys, "board") == 0)   return &sysctl__nami_board_children;
	if (strcmp(subsys, "gpu") == 0)     return &sysctl__nami_gpu_children;
	if (strcmp(subsys, "display") == 0) return &sysctl__nami_display_children;
	if (strcmp(subsys, "power") == 0)   return &sysctl__nami_power_children;
	if (strcmp(subsys, "sched") == 0)   return &sysctl__nami_sched_children;
	if (strcmp(subsys, "ufs") == 0)     return &sysctl__nami_ufs_children;
	if (strcmp(subsys, "usb") == 0)     return &sysctl__nami_usb_children;
	if (strcmp(subsys, "net") == 0)     return &sysctl__nami_net_children;
	if (strcmp(subsys, "audio") == 0)   return &sysctl__nami_audio_children;
	if (strcmp(subsys, "cam") == 0)     return &sysctl__nami_cam_children;
	if (strcmp(subsys, "input") == 0)   return &sysctl__nami_input_children;
	if (strcmp(subsys, "sec") == 0)     return &sysctl__nami_sec_children;
	if (strcmp(subsys, "debug") == 0)   return &sysctl__nami_debug_children;
	if (strcmp(subsys, "nami") == 0)    return &sysctl__nami_children;
	if (strcmp(subsys, "kern") == 0)    return &sysctl__kern_children;
	return NULL;
}

static unsigned int
nami_kpi_sysctl_flags_to_ctl(uint32_t flags)
{
	unsigned int ctl = CTLFLAG_LOCKED | CTLFLAG_OID2;
	if ((flags & NAMI_SYSCTL_RW) != 0) {
		ctl |= CTLFLAG_RW;
	} else {
		ctl |= CTLFLAG_RD;
	}
	if ((flags & NAMI_SYSCTL_ANYBODY) != 0) {
		ctl |= CTLFLAG_ANYBODY;
	}
	if ((flags & NAMI_SYSCTL_MASKED) != 0) {
		ctl |= CTLFLAG_MASKED;
	}
	return ctl;
}

static nami_sysctl_oid_t
nami_kpi_sysctl_add_common(const char *subsys, const char *name,
    unsigned int ctltype, uint32_t flags, void *arg1, int arg2,
    nami_sysctl_handler_t handler, const char *fmt, const char *descr)
{
	struct sysctl_oid_list *parent = nami_kpi_sysctl_parent(subsys);
	if (parent == NULL || name == NULL || name[0] == '\0' || handler == NULL || fmt == NULL) {
		return NULL;
	}
	struct sysctl_oid *oid = kalloc_type(struct sysctl_oid, Z_WAITOK | Z_ZERO);
	if (oid == NULL) {
		return NULL;
	}
	oid->oid_parent = parent;
	oid->oid_number = OID_AUTO;
	oid->oid_kind = (int)(ctltype | nami_kpi_sysctl_flags_to_ctl(flags));
	oid->oid_arg1 = arg1;
	oid->oid_arg2 = arg2;
	oid->oid_name = name;
	oid->oid_handler = handler;
	oid->oid_fmt = fmt;
	oid->oid_descr = descr != NULL ? descr : "";
	oid->oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(oid);
	return oid;
}

nami_sysctl_oid_t
nami_kpi_sysctl_add_int(const char *subsys, const char *name,
    uint32_t flags, int *ptr, const char *descr)
{
	if (ptr == NULL) {
		return NULL;
	}
	return nami_kpi_sysctl_add_common(subsys, name, CTLTYPE_INT, flags,
	    ptr, 0, sysctl_handle_int, "I", descr);
}

nami_sysctl_oid_t
nami_kpi_sysctl_add_uint(const char *subsys, const char *name,
    uint32_t flags, unsigned int *ptr, const char *descr)
{
	if (ptr == NULL) {
		return NULL;
	}
	return nami_kpi_sysctl_add_common(subsys, name, CTLTYPE_INT, flags,
	    ptr, 0, sysctl_handle_int, "IU", descr);
}

nami_sysctl_oid_t
nami_kpi_sysctl_add_quad(const char *subsys, const char *name,
    uint32_t flags, int64_t *ptr, const char *descr)
{
	if (ptr == NULL) {
		return NULL;
	}
	return nami_kpi_sysctl_add_common(subsys, name, CTLTYPE_QUAD, flags,
	    ptr, 0, sysctl_handle_quad, "Q", descr);
}

nami_sysctl_oid_t
nami_kpi_sysctl_add_string(const char *subsys, const char *name,
    uint32_t flags, char *buf, size_t len, const char *descr)
{
	if (buf == NULL) {
		return NULL;
	}
	return nami_kpi_sysctl_add_common(subsys, name, CTLTYPE_STRING, flags,
	    buf, (int)len, sysctl_handle_string, "A", descr);
}

nami_sysctl_oid_t
nami_kpi_sysctl_add_proc(const char *subsys, const char *name,
    uint32_t flags, const char *fmt, void *arg1, int arg2,
    nami_sysctl_handler_t handler, const char *descr)
{
	if (fmt == NULL || fmt[0] == '\0') {
		return NULL;
	}
	unsigned int ctltype = CTLTYPE_OPAQUE;
	if (fmt[0] == 'I') {
		ctltype = CTLTYPE_INT;
	} else if (fmt[0] == 'Q') {
		ctltype = CTLTYPE_QUAD;
	} else if (fmt[0] == 'A') {
		ctltype = CTLTYPE_STRING;
	}
	return nami_kpi_sysctl_add_common(subsys, name, ctltype, flags,
	    arg1, arg2, handler, fmt, descr);
}

void
nami_kpi_sysctl_remove(nami_sysctl_oid_t oid)
{
	if (oid == NULL) {
		return;
	}
	sysctl_unregister_oid(oid);
	kfree_type(struct sysctl_oid, oid);
}

/*
 * kmem_alloc_contig: has no kext export in config/*.exports; DMA, SMMU/SYSMMU/M4U,
 * and PCIe drivers need physically contiguous buffers with alignment/address masks.
 */
kern_return_t
nami_kpi_kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask,
    uint32_t flags, vm_tag_t tag)
{
	return kmem_alloc_contig(map, addrp, size, mask, max_pnum, pnum_mask, (kma_flags_t)flags, tag);
}

/*
 * vnode_readdir64: vnode_open/vn_rdwr/vnode_getattr/vnode_setattr are exported in
 * BSDKernel.exports, but directory enumeration is private; used by ADSP firmware loader.
 */
errno_t
nami_kpi_vnode_readdir64(vnode_t vp, struct uio *uio, int flags,
    int *eofflag, int *numdirent, vfs_context_t ctx)
{
	return vnode_readdir64(vp, uio, flags, eofflag, numdirent, ctx);
}

/*
 * nami_kpi_cpu_number / nami_kpi_preemption_level: cpu_number() and
 * get_preemption_level() are in Private.arm64.exports; portable per-CPU
 * profilers and storage/bus drivers call these wrappers (SYS-80).
 */
int
nami_kpi_cpu_number(void)
{
	return cpu_number();
}

int
nami_kpi_preemption_level(void)
{
	return get_preemption_level();
}

/*
 * nami_kpi_adt_get_prop: SecureDTLookupEntry() and SecureDTGetProperty() are
 * in Private.exports; portable kexts use this helper to read boot-time ADT
 * properties (such as /nami-ufs reg) without depending on Private.exports (SYS-80).
 */
bool
nami_kpi_adt_get_prop(const char *path, const char *prop,
    const void **out_data, uint32_t *out_size)
{
	if (path == NULL || prop == NULL) {
		return false;
	}
	DTEntry node = NULL;
	const void *data = NULL;
	unsigned int size = 0;
	if (SecureDTLookupEntry(NULL, path, &node) != kSuccess || node == NULL) {
		return false;
	}
	if (SecureDTGetProperty(node, prop, &data, &size) != kSuccess) {
		return false;
	}
	if (out_data != NULL) {
		*out_data = data;
	}
	if (out_size != NULL) {
		*out_size = (uint32_t)size;
	}
	return true;
}

/*
 * dlil_post_msg / proto_plumb / SIOCGIFMEDIA{32,64} / sync: internal BSD network
 * and VFS hooks not in BSDKernel.exports, used by portable network interface
 * drivers for link-state events, IPv4 plumbing, media queries, and bounded
 * pre-reboot VFS flush (SYS-80).
 */
void
nami_kpi_dlil_post_link_event(ifnet_t ifp, boolean_t up)
{
	if (ifp != NULL) {
		dlil_post_msg(ifp, KEV_DL_SUBCLASS, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF,
		    NULL, 0, FALSE);
	}
}

errno_t
nami_kpi_proto_plumb(protocol_family_t proto_family, ifnet_t ifp)
{
	return proto_plumb(proto_family, ifp);
}

int
nami_kpi_ifnet_ioctl_gifmedia(unsigned long cmd, void *data,
    int current_media, int active_media, int status,
    const int *media_list, int media_count)
{
	if (cmd != SIOCGIFMEDIA32 && cmd != SIOCGIFMEDIA64) {
		return EOPNOTSUPP;
	}
	if (data == NULL) {
		return EINVAL;
	}
	struct ifmediareq *ifmr = (struct ifmediareq *)data;
	user_addr_t list = (cmd == SIOCGIFMEDIA64) ?
	    ((struct ifmediareq64 *)ifmr)->ifmu_ulist :
	    CAST_USER_ADDR_T(((struct ifmediareq32 *)ifmr)->ifmu_ulist);
	ifmr->ifm_current = current_media;
	ifmr->ifm_active = active_media;
	ifmr->ifm_mask = 0;
	ifmr->ifm_status = status;
	int n = (media_list != NULL && media_count > 0) ? media_count : 0;
	if (list != USER_ADDR_NULL && ifmr->ifm_count > 0 && n > 0) {
		int to_copy = ifmr->ifm_count < n ? ifmr->ifm_count : n;
		ifmr->ifm_count = n;
		return copyout(media_list, list, (size_t)to_copy * sizeof(int));
	}
	ifmr->ifm_count = n;
	return 0;
}

void
nami_kpi_vfs_sync(void)
{
	int32_t rv = 0;
	(void)sync(kernproc, NULL, &rv);
}

/*
 * vm_shared_region_{get,start_address,deallocate}: private VM KPIs not in
 * config/*.exports; used by NFC debug logging to compute nfcd's dyld cache slide.
 */
kern_return_t
nami_kpi_task_shared_region_start(task_t task, uint64_t *start_out)
{
	if (task == NULL || start_out == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	vm_shared_region_t sr = vm_shared_region_get(task);
	if (sr == NULL) {
		return KERN_FAILURE;
	}
	mach_vm_offset_t sr_start = 0;
	kern_return_t kr = vm_shared_region_start_address(sr, &sr_start);
	vm_shared_region_deallocate(sr);
	if (kr == KERN_SUCCESS) {
		*start_out = (uint64_t)sr_start;
	}
	return kr;
}

/*
 * AMFI/Sandbox/Quarantine MACF policy registration bridge moved to
 * core/nami_amfi.c in SYS-79b (exports _nami_amfi_register_policy_init and
 * _nami_amfi_register_ops).
 */

/*
 * p_responsible_pid / task_get_audit_token: neither is exported in
 * xnu/src/config/*.exports; used by NamiAMFI.kext's Quarantine responsibility
 * attribution handler for tccd.
 */
pid_t
nami_kpi_proc_responsible_pid(proc_t p)
{
	return p != NULL ? p->p_responsible_pid : 0;
}

void
nami_kpi_task_get_audit_token(task_t task, audit_token_t *out)
{
	if (out == NULL) {
		return;
	}
	if (task == NULL) {
		memset(out, 0, sizeof(*out));
		return;
	}
	task_get_audit_token(task, out);
}

/*
 * cs_blob->csb_ro_addr / csb_entitlements: struct cs_blob is defined in private
 * ubc_internal.h (requiring CONFIG_MAX_CLUSTERS); NamiAMFI.kext checks whether a
 * newly added signature blob is writable and lacks parsed entitlements yet.
 */
bool
nami_kpi_csblob_is_writable_unattached(struct cs_blob *blob)
{
	return blob != NULL && blob != blob->csb_ro_addr && blob->csb_entitlements == NULL;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */

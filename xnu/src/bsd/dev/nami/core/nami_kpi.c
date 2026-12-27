/*
 * NamiOS kernel KPI bridge for drivers (AGENTS.md "Keep layers separable"; SYS-12 step 7).
 *
 * Every function here is a real (non-inline) wrapper around an internal Apple XNU symbol
 * that is absent from xnu/src/config/*.exports, with the reason documented beside it.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/sysctl.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>
#include <kern/task.h>
#include <net/dlil.h>
#include <net/kpi_protocol.h>
#include <pexpert/pexpert.h>
#include <arm/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_shared_region.h>
#include <vm/vm_shared_region_xnu.h>
#include <kern/processor.h>
#include "nami_kpi.h"

extern kern_return_t clear_wait(thread_t thread, wait_result_t result);
extern struct processor *thread_bind(struct processor *processor);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern vm_map_address_t phystokv(uint64_t pa);
extern boolean_t pmap_valid_address(uint64_t pa);
extern uint64_t ml_get_hwclock(void);
extern char kernel_uuid_string[];
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread);
extern unsigned int cpu_broadcast_xcall_simple(boolean_t self_xcall,
    void (*func)(void *), void *parm);
extern kern_return_t vm_shared_region_start_address(vm_shared_region_t, mach_vm_offset_t *);
struct sync_args;
extern int sync(proc_t p, struct sync_args *uap, int32_t *retval);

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
 * ml_io_map_unmappable / ml_io_map_wcomb / ml_io_unmap: only ml_io_map is exported.
 * Qualcomm drivers need explicit memory attributes (device/write-combined) for shared
 * carveouts/rings and must unmap temporary firmware/carveout windows on teardown.
 */
vm_offset_t
nami_kpi_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags)
{
	return ml_io_map_unmappable(phys_addr, size, flags);
}

vm_offset_t
nami_kpi_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size)
{
	return ml_io_map_wcomb(phys_addr, size);
}

void
nami_kpi_io_unmap(vm_offset_t addr, vm_size_t size)
{
	ml_io_unmap(addr, size);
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
 * clean_dcache / clean_dcache64 / CleanPoC_DcacheRegion / FlushPoC_DcacheRegion:
 * flush_dcache is exported, but clean-only (without invalidate) and PoC region helpers
 * used by SMMU page tables, DMA descriptors, and M2M scaler buffers are not exported.
 */
void
nami_kpi_clean_dcache(vm_offset_t addr, unsigned count, int phys)
{
	clean_dcache(addr, count, phys);
}

void
nami_kpi_clean_dcache64(addr64_t addr, unsigned count, int phys)
{
	clean_dcache64(addr, count, phys);
}

void
nami_kpi_clean_poc_dcache(vm_offset_t va, size_t length)
{
	CleanPoC_DcacheRegion(va, length);
}

void
nami_kpi_flush_poc_dcache(vm_offset_t va, size_t length)
{
	FlushPoC_DcacheRegion(va, length);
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
 * ml_get_hwclock: not in Mach.exports; RTC alarm self-test measures hardware clock
 * intervals across potential sleep boundaries.
 */
uint64_t
nami_kpi_hwclock(void)
{
	return ml_get_hwclock();
}

/*
 * kernel_uuid_string: not in config/*.exports; crash log header embeds the running
 * kernel UUID alongside the saved klog.
 */
const char *
nami_kpi_kernel_uuid_string(void)
{
	return kernel_uuid_string;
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
 * kmem_alloc_contig / kmem_alloc / kmem_free: under XNU_KERNEL_PRIVATE these expand to
 * unexported *_guard symbols, and kmem_alloc_contig has no kext export. DMA and SMMU
 * drivers need physically contiguous buffers with alignment/address masks.
 */
kern_return_t
nami_kpi_kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask,
    uint32_t flags, vm_tag_t tag)
{
	return kmem_alloc_contig(map, addrp, size, mask, max_pnum, pnum_mask, (kma_flags_t)flags, tag);
}

kern_return_t
nami_kpi_kmem_alloc(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    uint32_t flags, vm_tag_t tag)
{
	return kmem_alloc(map, addrp, size, (kma_flags_t)flags, tag);
}

void
nami_kpi_kmem_free(vm_map_t map, vm_offset_t addr, vm_size_t size)
{
	kmem_free(map, addr, size);
}

/*
 * vnode_size / vnode_setsize / vnode_readdir64: vnode_open and vn_rdwr are exported,
 * but file-size query/truncate and directory enumeration are private BSD VFS KPIs used
 * by ADSP/EFS/QSEE/location firmware and storage persistence.
 */
errno_t
nami_kpi_vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx)
{
	return vnode_size(vp, sizep, ctx);
}

errno_t
nami_kpi_vnode_setsize(vnode_t vp, off_t size, int ioflag, vfs_context_t ctx)
{
	return vnode_setsize(vp, size, ioflag, ctx);
}

errno_t
nami_kpi_vnode_readdir64(vnode_t vp, struct uio *uio, int flags,
    int *eofflag, int *numdirent, vfs_context_t ctx)
{
	return vnode_readdir64(vp, uio, flags, eofflag, numdirent, ctx);
}

/*
 * cpu_broadcast_xcall_simple: cpu_broadcast_xcall is exported, but *_simple is not;
 * CPU PMU configuration broadcasts register updates across all cores synchronously.
 */
unsigned int
nami_kpi_cpu_broadcast_xcall_simple(boolean_t self_xcall,
    void (*func)(void *), void *parm)
{
	return cpu_broadcast_xcall_simple(self_xcall, func, parm);
}

/*
 * dlil_post_msg / proto_plumb / sync: internal BSD network and VFS hooks not in
 * BSDKernel.exports, used by the USB-ECM debug/network interface for link-state events,
 * IPv4 plumbing, and bounded pre-reboot VFS flush.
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
nami_kpi_task_shared_region_start(task_t task, mach_vm_offset_t *start_out)
{
	if (task == NULL || start_out == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	vm_shared_region_t sr = vm_shared_region_get(task);
	if (sr == NULL) {
		return KERN_FAILURE;
	}
	kern_return_t kr = vm_shared_region_start_address(sr, start_out);
	vm_shared_region_deallocate(sr);
	return kr;
}

/*
 * AMFI/Sandbox/Quarantine MACF policy registration bridge (SYS-33): lets
 * bsd_init() invoke NamiAMFI (built-in or drop-in NamiAMFI.kext) without
 * calling a kext/driver symbol by name, and copes cleanly if absent.
 */
static void (*g_nami_amfi_policy_init_fn)(void);

void
nami_amfi_register_policy_init(void (*fn)(void))
{
	g_nami_amfi_policy_init_fn = fn;
}

void
nami_amfi_policy_init(void)
{
	if (g_nami_amfi_policy_init_fn != NULL) {
		g_nami_amfi_policy_init_fn();
	} else {
		printf("NAMI AMFI: no AMFI provider registered; MACF policies skipped\n");
	}
}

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

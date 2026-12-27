/*
 * NamiOS kernel KPI bridge for drivers (AGENTS.md "Keep layers separable"; SYS-12 step 7).
 *
 * Drivers in bsd/dev/nami/{qcom,periph}/ and iokit/Kernel/arm/nami/qcom/ use Apple's
 * exported kext KPIs (xnu/src/config/*.exports) first. For the small set of XNU internal
 * helpers that have no public kext export, real wrapper functions live here in core/ so
 * drivers stay decoupled from XNU's private symbol surface.
 */
#ifndef _NAMI_KPI_H_
#define _NAMI_KPI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <mach/boolean.h>
#include <mach/kern_return.h>
#include <mach/vm_types.h>
#include <kern/thread.h>
#include <kern/waitq.h>

#ifdef __cplusplus
extern "C" {
#endif

struct processor;
struct PE_Video;

/*
 * Version of the NamiOS kernel KPI bridge (SYS-23).
 * Bump whenever any nami_kpi_* signature or contract changes incompatibly.
 */
#define NAMI_KPI_ABI_VERSION 1u

/* Runtime ABI handshake for separately-compiled drop-in kexts. */
uint32_t nami_kpi_abi_version(void);

/* Wait-queue cancellation: assert_wait* and thread_block are exported, clear_wait is not. */
kern_return_t nami_kpi_clear_wait(thread_t thread, wait_result_t result);

/* Thread priority & CPU affinity: kernel_thread_start is exported, these two are not. */
kern_return_t     nami_kpi_kernel_thread_start_priority(thread_continue_t continuation,
                      void *parameter, integer_t priority, thread_t *new_thread);
struct processor *nami_kpi_thread_bind(struct processor *processor);

/* MMIO mapping/unmapping: only ml_io_map is exported; drivers need explicit attrs & unmap. */
vm_offset_t nami_kpi_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
vm_offset_t nami_kpi_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
void        nami_kpi_io_unmap(vm_offset_t addr, vm_size_t size);

/* Physical address translation & RAM-range validation (not in config/*.exports). */
uint64_t    nami_kpi_kvtophys(vm_offset_t va);
vm_offset_t nami_kpi_phystokv(uint64_t pa);
boolean_t   nami_kpi_pmap_valid_address(uint64_t pa);

/* Cache maintenance: flush_dcache is exported, clean-only & PoC region helpers are not. */
void nami_kpi_clean_dcache(vm_offset_t addr, unsigned count, int phys);
void nami_kpi_clean_dcache64(addr64_t addr, unsigned count, int phys);
void nami_kpi_clean_poc_dcache(vm_offset_t va, size_t length);
void nami_kpi_flush_poc_dcache(vm_offset_t va, size_t length);

/* Boot console geometry, hardware clock & kernel build UUID (not in config/*.exports). */
int         nami_kpi_pe_current_console(struct PE_Video *info);
uint64_t    nami_kpi_hwclock(void);
const char *nami_kpi_kernel_uuid_string(void);

#ifdef BSD_KERNEL_PRIVATE
#include <mach/message.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <vm/vm_kern.h>

/* Sysctl read/write helpers with change detection (not in BSDKernel.exports). */
int nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue,
        size_t valueSize, void *pValue, int *changed);
int nami_kpi_sysctl_io_string(struct sysctl_req *req, char *pValue,
        size_t valueSize, int trunc, int *changed);

/* Contiguous / guarded kernel allocations (kmem_alloc_contig & *_guard are not exported). */
kern_return_t nami_kpi_kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
                  vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask,
                  uint32_t flags, vm_tag_t tag);
kern_return_t nami_kpi_kmem_alloc(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
                  uint32_t flags, vm_tag_t tag);
void          nami_kpi_kmem_free(vm_map_t map, vm_offset_t addr, vm_size_t size);

/* Private VFS size & directory read helpers (vnode_open/vn_rdwr are exported, these are not). */
errno_t nami_kpi_vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx);
errno_t nami_kpi_vnode_setsize(vnode_t vp, off_t size, int ioflag, vfs_context_t ctx);
errno_t nami_kpi_vnode_readdir64(vnode_t vp, struct uio *uio, int flags,
            int *eofflag, int *numdirent, vfs_context_t ctx);

/* Broadcast cross-call simple wrapper (cpu_broadcast_xcall is exported, *_simple is not). */
unsigned int nami_kpi_cpu_broadcast_xcall_simple(boolean_t self_xcall,
                 void (*func)(void *), void *parm);

/* USB Ethernet link-state / IPv4 plumb / pre-reboot VFS sync (not in BSDKernel.exports). */
void    nami_kpi_dlil_post_link_event(ifnet_t ifp, boolean_t up);
errno_t nami_kpi_proto_plumb(protocol_family_t proto_family, ifnet_t ifp);
void    nami_kpi_vfs_sync(void);

/* Shared region slide lookup (vm_shared_region_* are private VM KPIs, not exported). */
kern_return_t nami_kpi_task_shared_region_start(task_t task, mach_vm_offset_t *start_out);

/* AMFI/Quarantine MACF policy hooks & private proc/task/cs_blob accessors (not in config/*.exports). */
struct cs_blob;
void  nami_amfi_register_policy_init(void (*fn)(void));
void  nami_amfi_policy_init(void);
pid_t nami_kpi_proc_responsible_pid(proc_t p);
void  nami_kpi_task_get_audit_token(task_t task, audit_token_t *out);
bool  nami_kpi_csblob_is_writable_unattached(struct cs_blob *blob);
#endif /* BSD_KERNEL_PRIVATE */

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_KPI_H_ */

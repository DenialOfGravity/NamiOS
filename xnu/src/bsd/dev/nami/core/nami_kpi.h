/*
 * NamiOS kernel KPI bridge for drivers (AGENTS.md "Keep layers separable"; SYS-12, SYS-43).
 *
 * Drivers in bsd/dev/nami/{qcom,periph}/ and iokit/Kernel/arm/nami/qcom/ use Apple's
 * exported kext KPIs (xnu/src/config/*.exports) first. For the small set of XNU internal
 * helpers that have no public kext export, consolidated multi-SoC wrapper functions live
 * here in core/ so drivers stay decoupled from XNU's private symbol surface.
 *
 * ABI v2 (SYS-56):
 *   - NAMI_KPI_ABI_VERSION is 2u; all deprecated v1 compatibility shims have been removed.
 *   - All in-tree and SDK drivers use the active multi-SoC v2 KPI surface below.
 */
#ifndef _NAMI_KPI_H_
#define _NAMI_KPI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <mach/boolean.h>
#include <mach/kern_return.h>
#include <mach/mach_types.h>
#include <mach/vm_types.h>
#include <kern/thread.h>
#include <kern/waitq.h>
#include "nami_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

struct processor;
struct PE_Video;
struct cdevsw;
struct selinfo;
struct sysctl_oid;
struct sysctl_req;
struct uio;
struct vfs_context;
struct vnode;
#ifdef BSD_KERNEL_PRIVATE
struct ifnet;
typedef struct ifnet *nami_ifnet_ptr_t;
#else
struct __ifnet;
typedef struct __ifnet *nami_ifnet_ptr_t;
#endif

/*
 * Version of the NamiOS kernel KPI bridge (SYS-23, bumped to v2 in SYS-56).
 */
#define NAMI_KPI_ABI_VERSION 2u

/* ==========================================================================
 * Active multi-SoC v2-standard KPI surface
 * ========================================================================== */

/* Runtime ABI handshake for separately-compiled drop-in kexts. */
uint32_t nami_kpi_abi_version(void);

/* Wait-queue cancellation: assert_wait* and thread_block are exported, clear_wait is not. */
kern_return_t nami_kpi_clear_wait(thread_t thread, wait_result_t result);

/* Thread priority & CPU affinity: kernel_thread_start is exported, these are not. */
kern_return_t     nami_kpi_kernel_thread_start_priority(thread_continue_t continuation,
                      void *parameter, integer_t priority, thread_t *new_thread);
/* Soft-deprecated (SYS-79a): kept for v2 binary compat; use nami_kpi_thread_bind_cpu(). */
struct processor *nami_kpi_thread_bind(struct processor *processor);
/* Bind current thread to logical CPU `cpu` (>= 0), or unbind when `cpu < 0` (SYS-69). */
kern_return_t     nami_kpi_thread_bind_cpu(int cpu);

/*
 * Synchronous cross-CPU call (SYS-69).
 * Replaces Private.arm64.exports cpu_broadcast_xcall() for portable kexts.
 * Runs `fn(arg)` synchronously on all online CPUs (plus caller when `include_self` is true).
 * Returns the number of CPUs invoked (0 if `fn == NULL`).
 */
typedef void (*nami_xcall_fn_t)(void *arg);
unsigned int nami_kpi_cpu_xcall(bool include_self, nami_xcall_fn_t fn, void *arg);

/*
 * Portable wired kernel VM and physically contiguous DMA page allocation (SYS-69).
 * Replaces Unsupported.exports kmem_alloc_external()/kmem_free_external() + kernel_map
 * and BSD_KERNEL_PRIVATE nami_kpi_kmem_alloc_contig(). Free both with nami_kpi_kmem_free().
 */
#define NAMI_KMEM_ZERO         (1u << 0) /* Zero-fill allocated pages (KMA_ZERO) */
#define NAMI_KMEM_DATA         (1u << 1) /* Pure data allocation (KMA_DATA) */
#define NAMI_KMEM_NOPAGEWAIT   (1u << 2) /* Non-blocking (KMA_NOPAGEWAIT) */

#define NAMI_CONTIG_ZERO       (1u << 0) /* Zero-fill allocated pages (KMA_ZERO) */
#define NAMI_CONTIG_DATA       (1u << 1) /* Pure data / DMA buffer (KMA_DATA) */
#define NAMI_CONTIG_NOPAGEWAIT (1u << 2) /* Non-blocking (KMA_NOPAGEWAIT) */
#define NAMI_CONTIG_32BIT      (1u << 3) /* Restrict physical pages below 4 GiB */

kern_return_t nami_kpi_kmem_alloc(vm_offset_t *addrp, vm_size_t size, uint32_t flags);
void          nami_kpi_kmem_free(vm_offset_t addr, vm_size_t size);
kern_return_t nami_kpi_alloc_contig(vm_offset_t *addrp, vm_size_t size,
                  vm_offset_t align_mask, uint64_t max_phys_addr, uint32_t flags);

/*
 * Portable C heap allocation (SYS-69).
 * Replaces private kalloc_type()/kalloc_data()/IOMalloc() macros (FROM_MACROS).
 * Allocations are zero-filled; free with nami_kpi_free(ptr, size).
 */
void *nami_kpi_alloc(size_t size);
void *nami_kpi_alloc_nowait(size_t size);
void  nami_kpi_free(void *ptr, size_t size);

/*
 * Portable opaque mutex, rwlock, and spinlock wrappers (SYS-69).
 * Replaces LCK_GRP_DECLARE / LCK_*_DECLARE macros (FROM_MACROS) so portable kexts
 * never pull _lck_*_startup_init private symbols.
 */
typedef struct nami_kpi_mtx  *nami_kpi_mtx_t;
typedef struct nami_kpi_rw   *nami_kpi_rw_t;
typedef struct nami_kpi_spin *nami_kpi_spin_t;

nami_kpi_mtx_t  nami_kpi_mtx_alloc(const char *name);
void            nami_kpi_mtx_free(nami_kpi_mtx_t mtx);
void            nami_kpi_mtx_lock(nami_kpi_mtx_t mtx);
bool            nami_kpi_mtx_trylock(nami_kpi_mtx_t mtx);
void            nami_kpi_mtx_unlock(nami_kpi_mtx_t mtx);
wait_result_t   nami_kpi_mtx_sleep(nami_kpi_mtx_t mtx, void *event,
                    int interruptible);
wait_result_t   nami_kpi_mtx_sleep_deadline(nami_kpi_mtx_t mtx, void *event,
                    int interruptible, uint64_t deadline);

nami_kpi_rw_t   nami_kpi_rw_alloc(const char *name);
void            nami_kpi_rw_free(nami_kpi_rw_t rw);
void            nami_kpi_rw_lock_shared(nami_kpi_rw_t rw);
void            nami_kpi_rw_lock_exclusive(nami_kpi_rw_t rw);
void            nami_kpi_rw_unlock_shared(nami_kpi_rw_t rw);
void            nami_kpi_rw_unlock_exclusive(nami_kpi_rw_t rw);

nami_kpi_spin_t nami_kpi_spin_alloc(const char *name);
void            nami_kpi_spin_free(nami_kpi_spin_t spin);
void            nami_kpi_spin_lock(nami_kpi_spin_t spin);
bool            nami_kpi_spin_trylock(nami_kpi_spin_t spin);
void            nami_kpi_spin_unlock(nami_kpi_spin_t spin);

/* Kernel VFS context, directory read, and rootfs readiness (vfs_context_kernel/vnode_readdir64/rootvnode are private; SYS-69, SYS-82, SYS-83). */
struct vfs_context *nami_kpi_vfs_context_kernel(void);
bool                nami_kpi_rootfs_ready(void);
int                 nami_kpi_vnode_readdir64(struct vnode *vp, struct uio *uio, int flags,
                        int *eofflag, int *numdirent, struct vfs_context *ctx);

/* Kernel panic state and bounded substring search (panic_active/strnstr are in Private.exports; SYS-82). */
bool  nami_kpi_panic_active(void);
char *nami_kpi_strnstr(const char *s, const char *find, size_t slen);

/* Character device kqueue support (cdevsw_setkqueueok is in Private.exports; SYS-83). */
int nami_kpi_cdevsw_setkqueueok(int maj, const struct cdevsw *csw, int extra_flags);

/*
 * Portable opaque struct selinfo allocator (SYS-83).
 * selrecord(), selwakeup(), and selthreadclear() are in BSDKernel.exports,
 * but struct selinfo layout is KERNEL_PRIVATE (embeds internal waitq/klist).
 */
struct selinfo *nami_kpi_selinfo_alloc(void);
void            nami_kpi_selinfo_free(struct selinfo *si);

/*
 * Portable AES-128-CBC / single-block ECB decryption (SYS-83).
 * aes_decrypt_key128() and aes_decrypt_cbc() are in Unsupported.exports;
 * portable Wi-Fi drivers (RFC 3394 WPA2 key unwrap) call this wrapper instead.
 * Passing iv == NULL uses an all-zero IV (1-block ECB when blocks == 1).
 */
int nami_kpi_aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16],
        const uint8_t *in, uint8_t *out, size_t blocks);

/*
 * Consolidated multi-SoC MMIO & carveout mapping (SYS-43).
 * Default (flags without NAMI_IO_MAP_PERMANENT) produces an unmappable kernel_map
 * mapping suitable for nami_kpi_io_unmap().
 *
 * nami_kpi_io_unmap() takes the address nami_kpi_io_map() returned and the same size;
 * neither has to be page aligned (the whole pages of the mapping are released). Never pass
 * it a NAMI_IO_MAP_PERMANENT or ml_io_map() mapping, or one made before the VM was up
 * (before STARTUP_SUB_KMEM): the kernel panics on those.
 */
#define NAMI_IO_MAP_ATTR_MASK    0x0Fu
#define NAMI_IO_MAP_DEVICE       0x00u /* Device-nGnRnE (VM_WIMG_IO) */
#define NAMI_IO_MAP_WCOMB        0x01u /* Normal Non-Cacheable / write-combining (VM_WIMG_WCOMB) */
#define NAMI_IO_MAP_POSTED       0x02u /* Device-nGnRE posted writes for PCIe BARs/doorbells */
#define NAMI_IO_MAP_CACHED       0x03u /* Normal Write-Back Cacheable (VM_WIMG_DEFAULT) */
#define NAMI_IO_MAP_GRE          0x04u /* Device-GRE (VM_WIMG_POSTED_COMBINED_REORDERED) */

#define NAMI_IO_MAP_READONLY     (1u << 4) /* VM_PROT_READ only (default: READ | WRITE) */
#define NAMI_IO_MAP_PERMANENT    (1u << 5) /* Permanent io_submap mapping (cannot be unmapped) */

vm_offset_t nami_kpi_io_map(uint64_t phys_addr, vm_size_t size, uint32_t flags);
void        nami_kpi_io_unmap(vm_offset_t addr, vm_size_t size);

/* Physical address translation & RAM-range validation (not in config/*.exports). */
uint64_t    nami_kpi_kvtophys(vm_offset_t va);
vm_offset_t nami_kpi_phystokv(uint64_t pa);
boolean_t   nami_kpi_pmap_valid_address(uint64_t pa);

/*
 * Consolidated multi-SoC cache maintenance (SYS-43).
 * Uses bounded chunking (<= 256 MiB per XNU call) so `size_t len` never truncates.
 */
#define NAMI_DCACHE_OP_MASK      0x0Fu
#define NAMI_DCACHE_CLEAN        0x00u /* Clean to PoC/PoU (CPU -> DMA) */
#define NAMI_DCACHE_FLUSH        0x01u /* Clean + Invalidate to PoC */
#define NAMI_DCACHE_INVALIDATE   0x02u /* Invalidate to PoC (edge lines safely cleaned+invalidated) */
#define NAMI_DCACHE_ICACHE_INV   0x03u /* Clean D-cache to PoU + Invalidate I-cache to PoU */

#define NAMI_DCACHE_POC          (0u << 4) /* Point of Coherency (default) */
#define NAMI_DCACHE_POU          (1u << 4) /* Point of Unification */
#define NAMI_DCACHE_PHYS         (1u << 5) /* addr is physical address (default: kernel VA) */
/* Hardware-coherent DMA (ACE-Lite/CCI/CMN): DMB OSH only, except that ICACHE_INV is still done. */
#define NAMI_DCACHE_DMA_COHERENT (1u << 6)
#define NAMI_DCACHE_FORCE        (1u << 7) /* Force clean bypassing XNU coherent-IO skip */

void nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags);

/*
 * Generic ARM SMCCC v1.1+ call (SYS-43).
 * Issues a single SMC #0 or HVC #0 with full a0..a7 in/out and zero vendor retry loops.
 * Vendor-specific quirks (such as Qualcomm's QCOM_SCM_INTERRUPTED == 1) live in vendor drivers.
 */
#define NAMI_SMCCC_CONDUIT_MASK  0x03u
#define NAMI_SMCCC_CONDUIT_AUTO  0x00u /* Select HVC vs SMC from FDT /psci method */
#define NAMI_SMCCC_CONDUIT_SMC   0x01u /* Force SMC #0 */
#define NAMI_SMCCC_CONDUIT_HVC   0x02u /* Force HVC #0 */

struct nami_smccc_res {
	uint64_t a0;
	uint64_t a1;
	uint64_t a2;
	uint64_t a3;
	uint64_t a4;
	uint64_t a5;
	uint64_t a6;
	uint64_t a7;
};

void nami_kpi_smccc_call(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint32_t flags, struct nami_smccc_res *res);

/*
 * Multi-SoC interrupt controller registration & control (SYS-43).
 * Currently backed by GICv3 SPIs (32..1019); extensible to ESPIs (4096..5119)
 * and ITS/LPIs (>= 8192) without ABI change.
 */
#define NAMI_IRQ_LEVEL_HIGH      0x00u      /* Level-triggered active-high (default) */
#define NAMI_IRQ_EDGE_RISING     (1u << 0)  /* Edge-triggered rising */
#define NAMI_IRQ_ROUTE_ANY       (1u << 1)  /* GICv3 1-of-N routing (IROUTER.IRM=1) if supported */
#define NAMI_IRQ_WAKE_SOURCE     (1u << 2)  /* Register INTID as AP sleep wake source */
#define NAMI_IRQ_START_MASKED    (1u << 3)  /* Attach handler without unmasking in distributor */
/* Optional wake-source classification bits [7:4] paired with NAMI_IRQ_WAKE_SOURCE (SYS-44). */
#define NAMI_IRQ_WAKE_CLASS_MASK 0xF0u
#define NAMI_IRQ_WAKE_GENERIC    (0u << 4)  /* Generic / broadcast timer wake source */
#define NAMI_IRQ_WAKE_PWRKEY     (1u << 4)  /* PMIC / power-key wake source */
#define NAMI_IRQ_WAKE_MODEM      (2u << 4)  /* Baseband control/IPC wake source */
#define NAMI_IRQ_WAKE_DATA       (3u << 4)  /* Cellular data-plane wake source */
#define NAMI_IRQ_WAKE_USB        (4u << 4)  /* USB controller wake source */
#define NAMI_IRQ_WAKE_WLAN       (5u << 4)  /* WLAN wake source */
#define NAMI_IRQ_AFFINITY_ANY    (~0ULL)    /* Pass to nami_kpi_irq_set_affinity() for 1-of-N */

typedef void (*nami_irq_handler_t)(void *arg);

/*
 * Return values of the int IRQ and MSI calls here: 0, or a NEGATIVE errno. (The
 * nami_*_register() calls elsewhere return positive errnos; compare with 0.)
 *   -ENODEV (-19)     no GIC, or no ITS
 *   -EINVAL (-22)     bad INTID, NULL handler, or an LPI that was not allocated
 *   -ENOTSUP (-45)    set_affinity: the GIC has no 1-of-N routing
 *   -ETIMEDOUT (-60)  detach: see below
 *   its_alloc_msi may also return -ENOMEM (-12), -EBUSY (-16), -ENOSPC (-28), -ETIMEDOUT.
 *
 * Handlers run in interrupt context on the CPU that took the interrupt. SGIs and PPIs
 * (INTID < 32) cannot be attached.
 *
 * Detach (nami_kpi_irq_detach, nami_kpi_its_msi_detach; nami_kpi_its_free_msi waits the same way, but returns nothing
 * and only logs a timeout):
 *   - From thread context it returns 0 once no CPU is in the handler and none will enter
 *     it: the argument may then be freed.
 *   - Do not hold anything the handler waits for (a lock it takes, an event it needs from
 *     this thread). If the handler is still running after 20 ms it returns -ETIMEDOUT:
 *     the handler is detached but still running, so keep the argument; calling detach
 *     again waits again.
 *   - Interrupts may be off, under the rule above.
 *   - From interrupt context (the handler itself, another handler, a timer callback) it
 *     detaches and returns 0 WITHOUT waiting: the handler may still be running (the
 *     caller itself, or another CPU), so do not free the argument there.
 *   - Do not attach the same INTID while another thread detaches it. Attaching over an
 *     attached INTID never mixes old and new handler and argument, but does not wait
 *     for the old handler either: detach first.
 */

int  nami_kpi_irq_attach(uint32_t intid, uint32_t flags, nami_irq_handler_t handler, void *arg);
int  nami_kpi_irq_detach(uint32_t intid);
void nami_kpi_irq_set_mask(uint32_t intid, bool masked);
int  nami_kpi_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any);

/*
 * GICv3 ITS / MSI-LPI allocation and doorbell helpers (SYS-50).
 * Cleanly return false / -ENODEV on SoCs without an `arm,gic-v3-its` node
 * (e.g. Pixel 5 / SM7250).
 */
struct nami_msi_msg {
	uint64_t doorbell_pa; /* Physical address device writes to (GITS_TRANSLATER) */
	uint32_t data;        /* 32-bit payload device writes (EventID) */
	uint32_t intid;       /* Allocated LPI INTID (>= 8192) */
};

bool nami_kpi_its_available(void);
int  nami_kpi_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
         uint32_t count, struct nami_msi_msg *out_msgs);
void nami_kpi_its_free_msi(uint32_t its_phandle, uint32_t device_id,
         uint32_t count, const struct nami_msi_msg *msgs);
int  nami_kpi_its_msi_attach(uint32_t intid, nami_irq_handler_t handler, void *arg);
int  nami_kpi_its_msi_detach(uint32_t intid);
void nami_kpi_its_msi_set_mask(uint32_t intid, bool masked);

/*
 * Vendor-neutral DMA buffer / scatter-gather pinning (SYS-43).
 * Implemented by iokit/Kernel/arm/nami/NamiVideoMMU.cpp on IOMemoryDescriptor.
 */
typedef struct nami_dma_pin *nami_dma_pin_t;

struct nami_dma_surface_info {
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint32_t pixel_format;
};

nami_dma_pin_t nami_kpi_dma_pin_user(task_t task, uint64_t addr, uint64_t len, int *err);
nami_dma_pin_t nami_kpi_dma_pin_phys(uint64_t pa, uint64_t len, int *err);
nami_dma_pin_t nami_kpi_dma_pin_surface(uint32_t surface_id, uint64_t *len_out,
                   struct nami_dma_surface_info *info_out, int *err);
nami_dma_pin_t nami_kpi_dma_alloc_kbuf(uint64_t len, void **kva_out, int *err);
uint64_t       nami_kpi_dma_get_segment(nami_dma_pin_t pin, uint64_t offset,
                   uint64_t *pa_out, uint64_t *len_out);
void           nami_kpi_dma_unpin(nami_dma_pin_t pin);

/*
 * Boot console geometry, raw hardware clock, and public-C sleep/spin helpers
 * (delay / delay_for_interval are in Unsupported.exports and IOSleep/IODelay
 * live in C++ IOKit/IOLib.h).
 * nami_kpi_hwclock() is retained because nami_power.c compares sleep wake deadlines
 * directly against raw ml_get_hwclock() ticks; mach_continuous_time() includes
 * rtclock_base_abstime + sleep offset and is not in the same epoch.
 */
int      nami_kpi_pe_current_console(struct PE_Video *info);
uint64_t nami_kpi_hwclock(void);
void     nami_kpi_sleep_ms(uint32_t ms);
void     nami_kpi_sleep_leeway_ms(uint32_t ms, uint32_t leeway_ms);
void     nami_kpi_delay_us(uint32_t us);

/* Sysctl read/write helpers with change detection (not in BSDKernel.exports). */
int nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue,
        size_t valueSize, void *pValue, int *changed);
int nami_kpi_sysctl_io_string(struct sysctl_req *req, char *pValue,
        size_t valueSize, int trunc, int *changed);

/*
 * Dynamic portable sysctl registration under `nami.<subsys>.<name>` (SYS-69).
 * Replaces static SYSCTL_* macros (which pull _sysctl_register_oid_early FROM_MACROS
 * under XNU_KERNEL_PRIVATE or embed struct sysctl_oid layout in kext binaries).
 * `subsys` is one of: "board", "gpu", "display", "power", "sched", "ufs", "usb",
 * "net", "audio", "cam", "input", "sec", "debug" (or "nami"; "kern" is accepted
 * only for legacy ABI sysctls explicitly preserved by AGENTS.md).
 * String literals passed for `name`, `fmt`, and `descr` must remain valid while registered.
 */
typedef struct sysctl_oid *nami_sysctl_oid_t;
typedef int (*nami_sysctl_handler_t)(struct sysctl_oid *oidp, void *arg1, int arg2,
    struct sysctl_req *req);

#define NAMI_SYSCTL_RD       (1u << 0) /* Read-only (CTLFLAG_RD | CTLFLAG_LOCKED) */
#define NAMI_SYSCTL_RW       (1u << 1) /* Read-write (CTLFLAG_RW | CTLFLAG_LOCKED) */
#define NAMI_SYSCTL_ANYBODY  (1u << 2) /* Non-root writable (CTLFLAG_ANYBODY) */
#define NAMI_SYSCTL_MASKED   (1u << 3) /* Hidden from sysctl -a (CTLFLAG_MASKED) */

nami_sysctl_oid_t nami_kpi_sysctl_add_int(const char *subsys, const char *name,
                      uint32_t flags, int *ptr, const char *descr);
nami_sysctl_oid_t nami_kpi_sysctl_add_uint(const char *subsys, const char *name,
                      uint32_t flags, unsigned int *ptr, const char *descr);
nami_sysctl_oid_t nami_kpi_sysctl_add_quad(const char *subsys, const char *name,
                      uint32_t flags, int64_t *ptr, const char *descr);
nami_sysctl_oid_t nami_kpi_sysctl_add_string(const char *subsys, const char *name,
                      uint32_t flags, char *buf, size_t len, const char *descr);
nami_sysctl_oid_t nami_kpi_sysctl_add_proc(const char *subsys, const char *name,
                      uint32_t flags, const char *fmt, void *arg1, int arg2,
                      nami_sysctl_handler_t handler, const char *descr);
void              nami_kpi_sysctl_remove(nami_sysctl_oid_t oid);

/*
 * Logical CPU index and preemption disable depth (SYS-80).
 * cpu_number() and get_preemption_level() live in Private.arm64.exports;
 * portable per-CPU profilers and storage/bus drivers call these wrappers instead.
 */
int nami_kpi_cpu_number(void);
int nami_kpi_preemption_level(void);

/*
 * Read a property from an Apple Device Tree (ADT) node by path (SYS-80).
 * SecureDTLookupEntry() and SecureDTGetProperty() live in Private.exports;
 * portable kexts use this wrapper to read boot-time ADT properties (e.g. /nami-ufs).
 * Returns true if the node and property exist, storing the raw pointer and byte size.
 */
bool nami_kpi_adt_get_prop(const char *path, const char *prop,
        const void **out_data, uint32_t *out_size);

/*
 * Portable BSD network interface helpers & pre-reboot VFS sync (SYS-80).
 * dlil_post_msg(), proto_plumb(), sync(), and SIOCGIFMEDIA{32,64} / struct
 * ifmediareq{32,64} are private to XNU; portable network interface kexts use
 * these wrappers alongside public <net/kpi_interface.h> and <sys/kpi_socket.h>.
 * nami_kpi_ifnet_ioctl_gifmedia() returns EOPNOTSUPP when cmd is not
 * SIOCGIFMEDIA32/SIOCGIFMEDIA64, or 0 / copyout errno when handled.
 */
void nami_kpi_dlil_post_link_event(nami_ifnet_ptr_t ifp, boolean_t up);
int  nami_kpi_proto_plumb(uint32_t proto_family, nami_ifnet_ptr_t ifp);
int  nami_kpi_ifnet_ioctl_gifmedia(unsigned long cmd, void *data,
        int current_media, int active_media, int status,
        const int *media_list, int media_count);
void nami_kpi_vfs_sync(void);

/* Shared region slide lookup (vm_shared_region_* are private VM KPIs, not exported). */
kern_return_t nami_kpi_task_shared_region_start(task_t task, uint64_t *start_out);

#ifdef BSD_KERNEL_PRIVATE
#include <mach/message.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <vm/vm_kern.h>

/*
 * Prototypes for Apple's exported kmem_alloc_external / kmem_free_external
 * (xnu/src/config/Unsupported.exports), which are hidden behind inline
 * *_guard wrappers when XNU_KERNEL_PRIVATE is defined.
 */
extern kern_return_t kmem_alloc_external(vm_map_t map, vm_offset_t *addrp, vm_size_t size);
extern void          kmem_free_external(vm_map_t map, vm_offset_t addr, vm_size_t size);

/* Contiguous aligned kernel allocations (kmem_alloc_contig is not exported; needed for SMMU/DMA). */
kern_return_t nami_kpi_kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
                  vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask,
                  uint32_t flags, vm_tag_t tag);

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

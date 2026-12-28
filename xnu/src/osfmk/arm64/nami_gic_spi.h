/*
 * nami_gic_spi.h — NamiOS GICv3 SPI dispatch, CPU resume, and pe_init_fiq
 * helpers extracted out of pexpert/arm/pe_fiq.c (SYS-42, extended in SYS-43).
 */
#ifndef _ARM64_NAMI_GIC_SPI_H_
#define _ARM64_NAMI_GIC_SPI_H_

#include <stdbool.h>
#include <stdint.h>
#include <mach/vm_types.h>
#include <pexpert/device_tree.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef __cplusplus
extern "C" {
#endif

/* Tiny accessors provided by pexpert/arm/pe_fiq.c */
vm_offset_t sweet_gic_gicd_base(void);
vm_offset_t sweet_gic_pe_base(void);

/* pe_init_fiq() hooks implemented in osfmk/platform/nami/nami_gic_spi.c */
void nami_gic_init_vtimer(DTEntry entry);
void nami_gic_pe_init_tail(vm_offset_t gicd_base, vm_offset_t gicr_pe_base);

/* Multi-SoC IRQ flags matching core/nami_kpi.h NAMI_IRQ_* (SYS-43). */
#define NAMI_GIC_IRQ_LEVEL_HIGH    0x00u
#define NAMI_GIC_IRQ_EDGE_RISING   (1u << 0)
#define NAMI_GIC_IRQ_ROUTE_ANY     (1u << 1)
#define NAMI_GIC_IRQ_WAKE_SOURCE   (1u << 2)
#define NAMI_GIC_IRQ_START_MASKED  (1u << 3)
#define NAMI_GIC_IRQ_AFFINITY_ANY  (~0ULL)

/* Consolidated GICv3 IRQ backend (backs core/nami_kpi.c nami_kpi_irq_*). */
extern uint32_t sweet_vtimer_intid;
int  nami_gic_irq_attach(uint32_t intid, uint32_t flags, void (*fn)(void *arg), void *arg);
int  nami_gic_irq_detach(uint32_t intid);
void nami_gic_irq_set_mask(uint32_t intid, bool masked);
int  nami_gic_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any);
bool nami_gic_irq_is_wake(uint32_t intid);

bool sweet_spi_dispatch(uint32_t intid);
void sweet_gic_cpu_resume(void);
void sweet_gicd_rwp_wait(void);

#ifndef NAMI_KPI_ABI_V1_COMPAT
#define NAMI_KPI_ABI_V1_COMPAT 1
#endif

#if NAMI_KPI_ABI_V1_COMPAT
/* Deprecated v1 compat shims (kept for NAMI_KPI_ABI_VERSION=1; drop on v2). */
bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
bool sweet_spi_route_any(uint32_t intid);
void sweet_spi_mask(uint32_t intid, bool masked);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ARM64_BOARD_CONFIG_NAMI */

#endif /* _ARM64_NAMI_GIC_SPI_H_ */

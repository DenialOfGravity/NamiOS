/*
 * nami_gic_spi.h — NamiOS GICv3 SPI dispatch, CPU resume, and pe_init_fiq
 * helpers extracted out of pexpert/arm/pe_fiq.c (SYS-42).
 */
#ifndef _ARM64_NAMI_GIC_SPI_H_
#define _ARM64_NAMI_GIC_SPI_H_

#include <stdbool.h>
#include <stdint.h>
#include <mach/vm_types.h>
#include <pexpert/device_tree.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

/* Tiny accessors provided by pexpert/arm/pe_fiq.c */
vm_offset_t sweet_gic_gicd_base(void);
vm_offset_t sweet_gic_pe_base(void);

/* pe_init_fiq() hooks implemented in osfmk/platform/nami/nami_gic_spi.c */
void nami_gic_init_vtimer(DTEntry entry);
void nami_gic_pe_init_tail(vm_offset_t gicd_base, vm_offset_t gicr_pe_base);

/* Exported/external SPI & GIC helpers (NAMI_KPI_ABI_VERSION = 1) */
extern uint32_t sweet_vtimer_intid;
bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
bool sweet_spi_route_any(uint32_t intid);
void sweet_spi_mask(uint32_t intid, bool masked);
bool sweet_spi_dispatch(uint32_t intid);
void sweet_gic_cpu_resume(void);
void sweet_gicd_rwp_wait(void);

#endif /* ARM64_BOARD_CONFIG_NAMI */

#endif /* _ARM64_NAMI_GIC_SPI_H_ */

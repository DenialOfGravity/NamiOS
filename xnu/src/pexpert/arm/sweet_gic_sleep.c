/*
 * PWR-01: System-sleep GICv3 wake-SPI priority/routing helpers for SM7250 (redfin).
 *
 * Ported from ios-redfin PWR-09 (pe_fiq.c) into a SWEET-owned file so
 * pexpert/arm/pe_fiq.c stays cleanly rebaseable.
 *
 * Never disables driver SPIs in GICD_ICENABLER (disabling shared interrupts
 * breaks peripherals on wake). Instead, raises wake-enabled SPIs and the
 * local/broadcast timers to priority 0x40, routes wake SPIs to CPU 0 (MPIDR 0),
 * and sets ICC_PMR_EL1 = 0x80 so normal-priority (0xA0) SPIs stay enabled yet masked.
 */
#include <stdint.h>
#include <stdbool.h>
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET) && HAS_GIC_V3

#include <mach/vm_types.h>
#include <arm64/proc_reg.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/arm64/nami_board.h>

#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))

#define SWEET_SYSSLEEP_WAKE_PWRKEY  (1u << 0)
#define SWEET_SYSSLEEP_WAKE_MODEM   (1u << 2)
#define SWEET_SYSSLEEP_WAKE_USB     (1u << 3)
#define SWEET_SYSSLEEP_WAKE_WLAN    (1u << 4)

extern uint32_t sweet_vtimer_intid;
extern vm_offset_t sweet_gic_gicd_base(void);
extern vm_offset_t sweet_gic_pe_base(void);
extern void sweet_gicd_rwp_wait(void);
extern void nami_gic_irq_set_mask(uint32_t intid, bool masked);
extern bool nami_gic_irq_is_wake(uint32_t intid);
extern void sweet_gic_cpu_resume(void);

static const nami_irq_id_t sweet_syssleep_wlan_irq_ids[] = {
	NAMI_IRQ_WLAN_CE0, NAMI_IRQ_WLAN_CE1, NAMI_IRQ_WLAN_CE2, NAMI_IRQ_WLAN_CE3,
	NAMI_IRQ_WLAN_CE4, NAMI_IRQ_WLAN_CE5, NAMI_IRQ_WLAN_CE6, NAMI_IRQ_WLAN_CE7,
	NAMI_IRQ_WLAN_CE8, NAMI_IRQ_WLAN_CE9, NAMI_IRQ_WLAN_CE10, NAMI_IRQ_WLAN_CE11,
};
static const nami_irq_id_t sweet_syssleep_spi_ids[] = {
	NAMI_IRQ_BC_TIMER,
	NAMI_IRQ_IPCC,
	NAMI_IRQ_USB_DWC3,
	NAMI_IRQ_IPA_GSI,
	NAMI_IRQ_PMIC,
	NAMI_IRQ_WLAN_CE0, NAMI_IRQ_WLAN_CE1, NAMI_IRQ_WLAN_CE2, NAMI_IRQ_WLAN_CE3,
	NAMI_IRQ_WLAN_CE4, NAMI_IRQ_WLAN_CE5, NAMI_IRQ_WLAN_CE6, NAMI_IRQ_WLAN_CE7,
	NAMI_IRQ_WLAN_CE8, NAMI_IRQ_WLAN_CE9, NAMI_IRQ_WLAN_CE10, NAMI_IRQ_WLAN_CE11,
};
#define SWEET_SYSSLEEP_SPI_COUNT (sizeof(sweet_syssleep_spi_ids) / sizeof(sweet_syssleep_spi_ids[0]))
static uint32_t sweet_syssleep_saved_id[SWEET_SYSSLEEP_SPI_COUNT];
static uint8_t  sweet_syssleep_saved_prio[SWEET_SYSSLEEP_SPI_COUNT];
static uint64_t sweet_syssleep_saved_route[SWEET_SYSSLEEP_SPI_COUNT];
static bool     sweet_syssleep_gic_saved;
static bool     sweet_syssleep_usb_off;
static uint32_t sweet_syssleep_usb_intid;

bool sweet_gic_is_wlan_intid(uint32_t intid);
bool
sweet_gic_is_wlan_intid(uint32_t intid)
{
	if (intid == 0) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(sweet_syssleep_wlan_irq_ids) / sizeof(sweet_syssleep_wlan_irq_ids[0]); i++) {
		uint32_t id = 0;
		if (nami_soc_irq(sweet_syssleep_wlan_irq_ids[i], &id) && id == intid) {
			return true;
		}
	}
	return false;
}

static void
sweet_gicr_set_ppi_prio(uint32_t intid, uint8_t prio)
{
	vm_offset_t gicr_pe_base = sweet_gic_pe_base();
	if (!gicr_pe_base || intid >= 32) {
		return;
	}
	*(volatile uint8_t *)(gicr_pe_base + GICR_IPRIORITYR0 + intid) = prio;
	__builtin_arm_dsb(DSB_SY);
}

void sweet_gic_syssleep_enter(uint32_t wake_mask);
void
sweet_gic_syssleep_enter(uint32_t wake_mask)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base) {
		uint64_t boot_mpidr = __builtin_arm_rsr64("MPIDR_EL1") & 0xFF00FFFFFFULL;
		for (unsigned i = 0; i < SWEET_SYSSLEEP_SPI_COUNT; i++) {
			nami_irq_id_t kind = sweet_syssleep_spi_ids[i];
			uint32_t id = 0;
			if (!nami_soc_irq(kind, &id) || id < 32) {
				sweet_syssleep_saved_id[i] = 0;
				continue;
			}
			sweet_syssleep_saved_id[i] = id;
			sweet_syssleep_saved_prio[i] = *(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(id));
			sweet_syssleep_saved_route[i] = *(volatile uint64_t *)(gicd_base + GICD_IROUTER(id));
			bool arm = false;
			if (kind == NAMI_IRQ_BC_TIMER) {
				arm = true;
			} else if (kind == NAMI_IRQ_IPCC || kind == NAMI_IRQ_IPA_GSI) {
				arm = (wake_mask & SWEET_SYSSLEEP_WAKE_MODEM) != 0;
			} else if (kind == NAMI_IRQ_PMIC) {
				arm = (wake_mask & (SWEET_SYSSLEEP_WAKE_PWRKEY | SWEET_SYSSLEEP_WAKE_USB)) != 0;
			} else if (kind == NAMI_IRQ_USB_DWC3) {
				arm = (wake_mask & SWEET_SYSSLEEP_WAKE_USB) != 0;
				/*
				 * PWR-20: a cabled phone always has a USB event pending, and a pending SPI keeps CPU0 out of
				 * AOSS sleep. When USB is not a wake source, off until the wake (level: nothing is lost).
				 */
				if (!arm && (*(volatile uint32_t *)(gicd_base + GICD_ISENABLER(id / 32)) & (1u << (id % 32)))) {
					nami_gic_irq_set_mask(id, true);
					sweet_syssleep_usb_off = true;
					sweet_syssleep_usb_intid = id;
				}
			} else {
				arm = (wake_mask & SWEET_SYSSLEEP_WAKE_WLAN) != 0;
			}
			if (arm || (kind != NAMI_IRQ_USB_DWC3 && nami_gic_irq_is_wake(id))) {
				*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(id)) = 0x40;
				*(volatile uint64_t *)(gicd_base + GICD_IROUTER(id)) = boot_mpidr;
			}
		}
		sweet_gicd_rwp_wait();
		sweet_syssleep_gic_saved = true;
	}
	sweet_gicr_set_ppi_prio(sweet_vtimer_intid, 0x40);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0x80);
	__builtin_arm_isb(ISB_SY);
}

void sweet_gic_syssleep_cpu0_reinit(void);
void
sweet_gic_syssleep_cpu0_reinit(void)
{
	sweet_gic_cpu_resume();
	sweet_gicr_set_ppi_prio(sweet_vtimer_intid, 0x40);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0x80);
	__builtin_arm_isb(ISB_SY);
}

void sweet_gic_syssleep_exit(void);
void
sweet_gic_syssleep_exit(void)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base && sweet_syssleep_gic_saved) {
		for (unsigned i = 0; i < SWEET_SYSSLEEP_SPI_COUNT; i++) {
			uint32_t id = sweet_syssleep_saved_id[i];
			if (id == 0) {
				continue;
			}
			*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(id)) = sweet_syssleep_saved_prio[i];
			*(volatile uint64_t *)(gicd_base + GICD_IROUTER(id)) = sweet_syssleep_saved_route[i];
		}
		if (sweet_syssleep_usb_off) {
			sweet_syssleep_usb_off = false;
			if (sweet_syssleep_usb_intid != 0) {
				nami_gic_irq_set_mask(sweet_syssleep_usb_intid, false);
			}
		}
		sweet_gicd_rwp_wait();
		sweet_syssleep_gic_saved = false;
	}
	sweet_gicr_set_ppi_prio(sweet_vtimer_intid, 0xA0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);
	__builtin_arm_isb(ISB_SY);
}

#endif /* ARM64_BOARD_CONFIG_SWEET && HAS_GIC_V3 */

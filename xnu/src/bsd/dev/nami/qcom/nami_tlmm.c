/*
 * nami_tlmm.c — Shared Qualcomm TLMM v2 GPIO & summary-IRQ driver (SYS-14).
 *
 * Supports:
 *   - Multi-tile SoCs (SM7250 / lito: SOUTH / WEST / EAST tiles)
 *   - Flat single-tile SoCs (SM8350+ / generic `pinctrl` reg[0] + 0x1000 * pin)
 *
 * Per-pin MMIO pages are mapped lazily in thread context and published with
 * release semantics so interrupt handlers (touch, fingerprint) read/ack pins
 * lock-free with zero extra latency.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_startup.h"
#include "nami_tlmm.h"
#include "nami_stall.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#include "nami_kpi.h"
/* Uses nami_kpi_irq_* from core/nami_kpi.h (SYS-43). */

#define TLMM_MAX_PINS   256u
#define TLMM_PIN_STRIDE 0x1000u

/* Standard Qualcomm TLMM v2 per-pin register offsets */
#define TLMM_REG_CFG      0x0u
#define TLMM_REG_IO       0x4u
#define TLMM_REG_INTR_CFG 0x8u
#define TLMM_REG_INTR_ST  0xcu

/* INTR_CFG fields: [0] en, [1] pol, [3:2] detect, [4] raw_en, [7:5] target (3 = APPS) */
#define TLMM_INTR_APPS_RAW ((3u << 5) | (1u << 4))

enum tlmm_tile {
	TILE_FLAT = 0,
	TILE_SOUTH,
	TILE_WEST,
	TILE_EAST,
	TILE_NORTH,
	TILE_COUNT
};

static LCK_GRP_DECLARE(tlmm_grp, "nami_tlmm");
static LCK_MTX_DECLARE(tlmm_mtx, &tlmm_grp);

static bool tlmm_inited;
static bool tlmm_ready;
static bool tlmm_is_lito;
static uint64_t tlmm_tile_pa[TILE_COUNT];
static uint32_t tlmm_summary_intid;
static vm_offset_t tlmm_pin_va[TLMM_MAX_PINS];
static uint64_t tlmm_pin_pa_cache[TLMM_MAX_PINS];

/*
 * SM7250 (lito) GPIO-to-tile assignment from Linux drivers/pinctrl/qcom/pinctrl-lito.c.
 * Every pin 0..118 lives in SOUTH, WEST, or EAST at tile_base + 0x1000 * pin.
 */
static enum tlmm_tile
lito_pin_tile(unsigned pin)
{
	switch (pin) {
	/* WEST tile */
	case 0 ... 11:
	case 46 ... 58:
	case 60 ... 63:
	case 66:
	case 87 ... 90:
	case 106 ... 118:
		return TILE_WEST;
	/* SOUTH tile */
	case 64 ... 65:
	case 76 ... 86:
	case 91 ... 105:
		return TILE_SOUTH;
	/* EAST tile */
	case 12 ... 45:
	case 59:
	case 67 ... 75:
		return TILE_EAST;
	default:
		return TILE_FLAT;
	}
}

static uint32_t
tlmm_rd(vm_offset_t va, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(va + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
tlmm_wr(vm_offset_t va, uint32_t off, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(va + off) = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

static void
tlmm_probe_locked(void)
{
	if (tlmm_inited) {
		return;
	}
	tlmm_inited = true;

	uint64_t base_pa = 0;
	if (!nami_soc_pa(NAMI_PA_TLMM, &base_pa) && nami_fdt_available()) {
		int depth = 0;
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_next_node(n, &depth)) != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_node_enabled(n)) {
				continue;
			}
			if (nami_fdt_node_compatible_contains(n, "-pinctrl") ||
			    nami_fdt_node_compatible_contains(n, "-tlmm")) {
				if (nami_fdt_get_prop(n, "gpio-controller", NULL) != NULL &&
				    nami_fdt_get_reg(n, 0, &base_pa, NULL) && base_pa != 0) {
					break;
				}
			}
		}
	}
	if (base_pa == 0) {
		printf("NAMI TLMM: missing tlmm address (board/FDT), skipping\n");
		return;
	}

	tlmm_tile_pa[TILE_FLAT] = base_pa;
	(void)nami_soc_pa(NAMI_PA_TLMM_SOUTH, &tlmm_tile_pa[TILE_SOUTH]);
	(void)nami_soc_pa(NAMI_PA_TLMM_WEST,  &tlmm_tile_pa[TILE_WEST]);
	(void)nami_soc_pa(NAMI_PA_TLMM_EAST,  &tlmm_tile_pa[TILE_EAST]);

	/* Detect SM7250/lito tiled layout from FDT compatible or board soc. */
	const char *soc = nami_board_soc();
	if (soc && !strcmp(soc, "sm7250")) {
		tlmm_is_lito = true;
	}
	if (nami_fdt_available()) {
		nami_fdt_node_t pn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,lito-pinctrl");
		if (pn != NAMI_FDT_NODE_INVALID) {
			tlmm_is_lito = true;
			(void)nami_fdt_get_irq(pn, 0, &tlmm_summary_intid);
		} else {
			/* Generic pinctrl summary IRQ discovery for non-lito SoCs. */
			int depth = 0;
			nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
			while ((n = nami_fdt_next_node(n, &depth)) != NAMI_FDT_NODE_INVALID) {
				if (nami_fdt_node_enabled(n) &&
				    nami_fdt_get_prop(n, "gpio-controller", NULL) != NULL &&
				    (nami_fdt_node_compatible_contains(n, "-pinctrl") ||
				    nami_fdt_node_compatible_contains(n, "-tlmm"))) {
					(void)nami_fdt_get_irq(n, 0, &tlmm_summary_intid);
					break;
				}
			}
		}
	}
	if (tlmm_summary_intid == 0) {
		(void)nami_soc_irq(NAMI_IRQ_TOUCH, &tlmm_summary_intid);
	}
	/* If lito is detected via FDT-only without tile addrs in board table, derive from base. */
	if (tlmm_is_lito) {
		if (tlmm_tile_pa[TILE_SOUTH] == 0) {
			tlmm_tile_pa[TILE_SOUTH] = base_pa + 0x100000ULL;
		}
		if (tlmm_tile_pa[TILE_WEST] == 0) {
			tlmm_tile_pa[TILE_WEST] = base_pa + 0x500000ULL;
		}
		if (tlmm_tile_pa[TILE_EAST] == 0) {
			tlmm_tile_pa[TILE_EAST] = base_pa + 0x900000ULL;
		}
	}
	tlmm_ready = true;
	printf("NAMI TLMM: base=%#llx layout=%s summary_irq=%u\n",
	    (unsigned long long)base_pa, tlmm_is_lito ? "lito-tiled" : "flat", tlmm_summary_intid);
}

bool
nami_tlmm_init(void)
{
	if (__atomic_load_n(&tlmm_ready, __ATOMIC_ACQUIRE)) {
		return true;
	}
	lck_mtx_lock(&tlmm_mtx);
	tlmm_probe_locked();
	bool ok = tlmm_ready;
	lck_mtx_unlock(&tlmm_mtx);
	return ok;
}

static uint64_t
tlmm_compute_pin_pa(unsigned pin)
{
	if (!tlmm_ready || pin >= TLMM_MAX_PINS) {
		return 0;
	}
	enum tlmm_tile t = tlmm_is_lito ? lito_pin_tile(pin) : TILE_FLAT;
	uint64_t tile_base = tlmm_tile_pa[t];
	if (tile_base == 0) {
		tile_base = tlmm_tile_pa[TILE_FLAT];
	}
	return tile_base ? (tile_base + (uint64_t)pin * TLMM_PIN_STRIDE) : 0;
}

static vm_offset_t
tlmm_pin_va_get(unsigned pin, bool may_map)
{
	if (pin >= TLMM_MAX_PINS) {
		return 0;
	}
	vm_offset_t va = __atomic_load_n(&tlmm_pin_va[pin], __ATOMIC_ACQUIRE);
	if (va != 0 || !may_map) {
		return va;
	}
	if (!nami_tlmm_init()) {
		return 0;
	}
	lck_mtx_lock(&tlmm_mtx);
	va = tlmm_pin_va[pin];
	if (va == 0) {
		uint64_t pa = tlmm_compute_pin_pa(pin);
		if (pa != 0) {
			va = ml_io_map((vm_offset_t)pa, TLMM_PIN_STRIDE);
			if (va != 0) {
				tlmm_pin_pa_cache[pin] = pa;
				__atomic_store_n(&tlmm_pin_va[pin], va, __ATOMIC_RELEASE);
			}
		}
	}
	lck_mtx_unlock(&tlmm_mtx);
	return va;
}

bool
nami_tlmm_pin_ready(unsigned pin)
{
	return tlmm_pin_va_get(pin, true) != 0;
}

uint64_t
nami_tlmm_pin_pa(unsigned pin)
{
	if (!tlmm_pin_va_get(pin, true)) {
		return 0;
	}
	return tlmm_pin_pa_cache[pin];
}

uint32_t
nami_gpio_cfg_raw_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	return va ? tlmm_rd(va, TLMM_REG_CFG) : 0;
}

void
nami_gpio_cfg_raw_write(unsigned pin, uint32_t cfg)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (va) {
		tlmm_wr(va, TLMM_REG_CFG, cfg);
	}
}

uint32_t
nami_gpio_io_raw_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	return va ? tlmm_rd(va, TLMM_REG_IO) : 0;
}

uint32_t
nami_gpio_irq_cfg_raw_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	return va ? tlmm_rd(va, TLMM_REG_INTR_CFG) : 0;
}

void
nami_gpio_irq_cfg_raw_write(unsigned pin, uint32_t intr_cfg)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (va) {
		tlmm_wr(va, TLMM_REG_INTR_CFG, intr_cfg);
	}
}

bool
nami_gpio_cfg(unsigned pin, unsigned func, unsigned pull, unsigned drive, bool out, bool high)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (!va) {
		return false;
	}
	if (out) {
		uint32_t io = (tlmm_rd(va, TLMM_REG_IO) & ~2u) | (high ? 2u : 0u);
		tlmm_wr(va, TLMM_REG_IO, io);
	}
	uint32_t cfg = tlmm_rd(va, TLMM_REG_CFG) & ~0x3ffu;
	cfg |= (pull & 3u) | ((func & 0xfu) << 2) | ((drive & 7u) << 6) | (out ? (1u << 9) : 0u);
	tlmm_wr(va, TLMM_REG_CFG, cfg);
	return true;
}

unsigned
nami_tlmm_gpio_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	return va ? (tlmm_rd(va, TLMM_REG_IO) & 1u) : 0u;
}

void
nami_tlmm_gpio_write(unsigned pin, bool high)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (!va) {
		return;
	}
	uint32_t io = (tlmm_rd(va, TLMM_REG_IO) & ~2u) | (high ? 2u : 0u);
	tlmm_wr(va, TLMM_REG_IO, io);
}

static uint32_t
tlmm_trigger_bits(unsigned trigger)
{
	switch (trigger) {
	case NAMI_GPIO_IRQ_LEVEL_LOW:    return TLMM_INTR_APPS_RAW;
	case NAMI_GPIO_IRQ_LEVEL_HIGH:   return TLMM_INTR_APPS_RAW | (1u << 1);
	case NAMI_GPIO_IRQ_EDGE_RISING:  return TLMM_INTR_APPS_RAW | (1u << 2) | (1u << 1);
	case NAMI_GPIO_IRQ_EDGE_FALLING: return TLMM_INTR_APPS_RAW | (2u << 2);
	case NAMI_GPIO_IRQ_EDGE_BOTH:    return TLMM_INTR_APPS_RAW | (3u << 2);
	default:                         return TLMM_INTR_APPS_RAW;
	}
}

bool
nami_gpio_irq_cfg(unsigned pin, unsigned trigger, bool enable)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (!va) {
		return false;
	}
	uint32_t v = tlmm_trigger_bits(trigger) | (enable ? 1u : 0u);
	tlmm_wr(va, TLMM_REG_INTR_CFG, v);
	return true;
}

void
nami_gpio_irq_enable(unsigned pin, bool enable)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		return;
	}
	uint32_t v = tlmm_rd(va, TLMM_REG_INTR_CFG);
	v = enable ? (v | 1u) : (v & ~1u);
	tlmm_wr(va, TLMM_REG_INTR_CFG, v);
}

bool
nami_gpio_irq_status(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	return va != 0 && (tlmm_rd(va, TLMM_REG_INTR_ST) & 1u) != 0;
}

void
nami_gpio_irq_clear(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (va) {
		tlmm_wr(va, TLMM_REG_INTR_ST, 0);
	}
}

/* ---- Shared TLMM summary GIC interrupt dispatcher ---- */

#define TLMM_MAX_HANDLERS 8u
struct tlmm_irq_slot {
	unsigned           pin;
	bool               active;
	bool               has_saved_intr;
	uint32_t           saved_intr_cfg;
	nami_tlmm_irq_fn_t fn;
	nami_gpio_irq_fn_t bus_fn;
	void              *arg;
};

static struct tlmm_irq_slot tlmm_handlers[TLMM_MAX_HANDLERS];
static unsigned tlmm_handler_n;
static bool tlmm_summary_attached;
static volatile uint32_t tlmm_unclaimed;

static void
tlmm_summary_isr(__unused void *arg)
{
	unsigned n = __atomic_load_n(&tlmm_handler_n, __ATOMIC_ACQUIRE);
	bool handled = false;
	for (unsigned i = 0; i < n; i++) {
		if (!__atomic_load_n(&tlmm_handlers[i].active, __ATOMIC_ACQUIRE)) {
			continue;
		}
		nami_gpio_irq_fn_t bus_fn = tlmm_handlers[i].bus_fn;
		if (bus_fn != NULL) {
			unsigned pin = tlmm_handlers[i].pin;
			if (nami_gpio_irq_status(pin)) {
				nami_gpio_irq_clear(pin);
				bus_fn(tlmm_handlers[i].arg);
				/* If callback masked the pin (e.g. level-low touch or storm guard),
				 * clear INTR_ST once more so no latched level lingers while masked. */
				vm_offset_t va = tlmm_pin_va_get(pin, false);
				if (va != 0 && !(tlmm_rd(va, TLMM_REG_INTR_CFG) & 1u)) {
					nami_gpio_irq_clear(pin);
				}
				handled = true;
			}
			continue;
		}
		nami_tlmm_irq_fn_t fn = tlmm_handlers[i].fn;
		if (fn && fn(tlmm_handlers[i].arg)) {
			handled = true;
		}
	}
	if (!handled && ++tlmm_unclaimed > 1000u && tlmm_summary_intid != 0) {
		nami_kpi_irq_set_mask(tlmm_summary_intid, true);
	}
}

bool
nami_tlmm_irq_register(unsigned pin, nami_tlmm_irq_fn_t fn, void *arg)
{
	if (!fn || !nami_tlmm_pin_ready(pin)) {
		return false;
	}
	lck_mtx_lock(&tlmm_mtx);
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (tlmm_handlers[i].active && tlmm_handlers[i].pin == pin && tlmm_handlers[i].fn == fn) {
			tlmm_handlers[i].arg = arg;
			lck_mtx_unlock(&tlmm_mtx);
			return true;
		}
	}
	unsigned idx = tlmm_handler_n;
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (!tlmm_handlers[i].active) {
			idx = i;
			break;
		}
	}
	if (idx >= TLMM_MAX_HANDLERS) {
		lck_mtx_unlock(&tlmm_mtx);
		printf("NAMI TLMM: IRQ handler table full (%u)\n", TLMM_MAX_HANDLERS);
		return false;
	}
	tlmm_handlers[idx].pin = pin;
	tlmm_handlers[idx].arg = arg;
	tlmm_handlers[idx].bus_fn = NULL;
	tlmm_handlers[idx].fn = fn;
	tlmm_handlers[idx].has_saved_intr = false;
	__atomic_store_n(&tlmm_handlers[idx].active, true, __ATOMIC_RELEASE);
	if (idx == tlmm_handler_n) {
		__atomic_store_n(&tlmm_handler_n, idx + 1u, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(&tlmm_mtx);
	return true;
}

bool
nami_tlmm_summary_attach(void)
{
	if (!nami_tlmm_init()) {
		return false;
	}
	lck_mtx_lock(&tlmm_mtx);
	if (!tlmm_summary_attached) {
		if (tlmm_summary_intid != 0) {
			tlmm_summary_attached = (nami_kpi_irq_attach(tlmm_summary_intid, NAMI_IRQ_LEVEL_HIGH,
			    tlmm_summary_isr, NULL) == 0);
		}
	}
	bool ok = tlmm_summary_attached;
	lck_mtx_unlock(&tlmm_mtx);
	return ok;
}

/* ---- Vendor-neutral core/nami_bus.h GPIO provider (SYS-45) ---- */

static bool
tlmm_bus_ready(__unused void *ctx)
{
	return nami_tlmm_init();
}

static bool
tlmm_bus_pin_ready(__unused void *ctx, uint32_t pin)
{
	return nami_tlmm_pin_ready(pin);
}

static int
tlmm_bus_config(__unused void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull,
    uint32_t drive_ma, uint32_t func)
{
	unsigned drv = NAMI_GPIO_DRV_2MA;
	if (drive_ma >= 4u) {
		unsigned steps = (drive_ma - 2u) / 2u;
		drv = steps > NAMI_GPIO_DRV_16MA ? NAMI_GPIO_DRV_16MA : steps;
	}
	bool out = (dir_flags & NAMI_GPIO_DIR_OUT) != 0;
	bool high = (dir_flags & NAMI_GPIO_OUT_HIGH) != 0;
	return nami_gpio_cfg(pin, func, pull, drv, out, high) ? 0 : ENODEV;
}

static int
tlmm_bus_read(__unused void *ctx, uint32_t pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (!va) {
		return -ENODEV;
	}
	return (int)(tlmm_rd(va, TLMM_REG_IO) & 1u);
}

static int
tlmm_bus_write(__unused void *ctx, uint32_t pin, int val)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (!va) {
		return ENODEV;
	}
	uint32_t io = (tlmm_rd(va, TLMM_REG_IO) & ~2u) | (val ? 2u : 0u);
	tlmm_wr(va, TLMM_REG_IO, io);
	return 0;
}

static int
tlmm_bus_irq_attach(__unused void *ctx, uint32_t pin, uint32_t trigger_flags,
    nami_gpio_irq_fn_t fn, void *arg)
{
	if (fn == NULL || !nami_tlmm_pin_ready(pin)) {
		return ENODEV;
	}
	if (!nami_tlmm_summary_attach()) {
		return ENODEV;
	}
	uint32_t trig = trigger_flags & NAMI_GPIO_IRQ_TRIGGER_MASK;
	bool start_masked = (trigger_flags & NAMI_GPIO_IRQ_START_MASKED) != 0;

	lck_mtx_lock(&tlmm_mtx);
	unsigned idx = tlmm_handler_n;
	bool found = false;
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (tlmm_handlers[i].active && tlmm_handlers[i].pin == pin && tlmm_handlers[i].bus_fn != NULL) {
			idx = i;
			found = true;
			break;
		}
	}
	if (!found) {
		for (unsigned i = 0; i < tlmm_handler_n; i++) {
			if (!tlmm_handlers[i].active) {
				idx = i;
				break;
			}
		}
	}
	if (idx >= TLMM_MAX_HANDLERS) {
		lck_mtx_unlock(&tlmm_mtx);
		printf("NAMI TLMM: IRQ handler table full (%u)\n", TLMM_MAX_HANDLERS);
		return ENOSPC;
	}
	if (!found) {
		tlmm_handlers[idx].saved_intr_cfg = nami_gpio_irq_cfg_raw_read(pin);
		tlmm_handlers[idx].has_saved_intr = true;
	}
	/* Configure trigger masked and clear any stale pending status before publishing handler. */
	(void)nami_gpio_irq_cfg(pin, trig, false);
	nami_gpio_irq_clear(pin);

	tlmm_handlers[idx].pin = pin;
	tlmm_handlers[idx].fn = NULL;
	tlmm_handlers[idx].arg = arg;
	tlmm_handlers[idx].bus_fn = fn;
	__atomic_store_n(&tlmm_handlers[idx].active, true, __ATOMIC_RELEASE);
	if (idx == tlmm_handler_n) {
		__atomic_store_n(&tlmm_handler_n, idx + 1u, __ATOMIC_RELEASE);
	}
	if (!start_masked) {
		nami_gpio_irq_enable(pin, true);
	}
	lck_mtx_unlock(&tlmm_mtx);
	return 0;
}

static int
tlmm_bus_irq_detach(__unused void *ctx, uint32_t pin)
{
	if (!nami_tlmm_pin_ready(pin)) {
		return ENODEV;
	}
	lck_mtx_lock(&tlmm_mtx);
	bool found = false;
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (tlmm_handlers[i].active && tlmm_handlers[i].pin == pin && tlmm_handlers[i].bus_fn != NULL) {
			uint32_t saved = tlmm_handlers[i].saved_intr_cfg;
			bool has_saved = tlmm_handlers[i].has_saved_intr;
			nami_gpio_irq_enable(pin, false);
			nami_gpio_irq_clear(pin);
			__atomic_store_n(&tlmm_handlers[i].active, false, __ATOMIC_RELEASE);
			tlmm_handlers[i].bus_fn = NULL;
			tlmm_handlers[i].arg = NULL;
			if (has_saved) {
				nami_gpio_irq_cfg_raw_write(pin, saved & ~1u);
				nami_gpio_irq_clear(pin);
				nami_gpio_irq_cfg_raw_write(pin, saved);
			}
			found = true;
			break;
		}
	}
	lck_mtx_unlock(&tlmm_mtx);
	return found ? 0 : ENOENT;
}

static int
tlmm_bus_irq_set_mask(__unused void *ctx, uint32_t pin, bool masked)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		return ENODEV;
	}
	if (masked) {
		nami_gpio_irq_enable(pin, false);
		nami_gpio_irq_clear(pin);
	} else {
		nami_gpio_irq_clear(pin);
		nami_gpio_irq_enable(pin, true);
	}
	return 0;
}

static int
tlmm_bus_get_info(__unused void *ctx, uint32_t pin, struct nami_gpio_info *out)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (!va) {
		return ENODEV;
	}
	uint32_t cfg = tlmm_rd(va, TLMM_REG_CFG);
	uint32_t io = tlmm_rd(va, TLMM_REG_IO);
	uint32_t intr = tlmm_rd(va, TLMM_REG_INTR_CFG);
	out->reg_pa = tlmm_pin_pa_cache[pin];
	out->raw_cfg = cfg;
	out->raw_io = io;
	out->raw_irq = intr;
	out->in_val = (uint8_t)(io & 1u);
	out->out_val = (uint8_t)((io >> 1) & 1u);
	out->is_output = (uint8_t)((cfg >> 9) & 1u);
	out->irq_enabled = (uint8_t)(intr & 1u);
	return 0;
}

static const struct nami_gpio_ops qcom_tlmm_gpio_ops = {
	NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
	.name         = "qcom-tlmm",
	.ready        = tlmm_bus_ready,
	.pin_ready    = tlmm_bus_pin_ready,
	.config       = tlmm_bus_config,
	.read         = tlmm_bus_read,
	.write        = tlmm_bus_write,
	.irq_attach   = tlmm_bus_irq_attach,
	.irq_detach   = tlmm_bus_irq_detach,
	.irq_set_mask = tlmm_bus_irq_set_mask,
	.get_info     = tlmm_bus_get_info,
};

static void
nami_tlmm_bus_startup(void)
{
	(void)nami_gpio_register(&qcom_tlmm_gpio_ops);
}
NAMI_STARTUP_ENTRY(5, "qcom-tlmm-bus", nami_tlmm_bus_startup);

#endif /* ARM64_BOARD_CONFIG_NAMI */

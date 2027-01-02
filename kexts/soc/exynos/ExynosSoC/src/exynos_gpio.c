/*
 * exynos_gpio.c — Multi-bank Samsung Exynos / Google Tensor (GS201) pinctrl
 * GPIO broker (`core/nami_bus.h` `nami_gpio_ops`) and physical key poller (SYS-78).
 *
 * Maps pinctrl controllers discovered from live FDT or /chosen/nami-board
 * (`gpio_alive_d`, `gpio_alive`, `gpio_hsi2`, `gpio_peric1`).
 *
 * Pin encoding within each controller:
 *   pin = (bank_reg_offset << 4) | bit_index   (bit_index in 0..7)
 * For example, in PERIC1 (0x10C40000):
 *   gpp20 (+0x00) pin 3 -> (0x00 << 4) | 3 = 0x003
 *   gpp23 (+0x60) pin 2 -> (0x60 << 4) | 2 = 0x602
 *   gpp25 (+0xa0) pin 0 -> (0xa0 << 4) | 0 = 0xa00
 *
 * Also polls GS201 physical buttons (Power gpa10-0, VolDown gpa10-1, VolUp gpa8-5,
 * adapted from hackios-cheetah-27.2/drivers/board/lynx_touch.c, APSL-2.0) and posts
 * them to `nami_hid_key_phys()`.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

extern void nami_hid_key_phys(int key, int down);

#define EXYNOS_GPIO_MAX_CTRL    16u
#define EXYNOS_GPIO_MAX_BANKS   24u
#define EXYNOS_GPIO_MAP_SIZE    0x1000u
#define EXYNOS_GPIO_BANK_STRIDE 0x20u

/* Standard Samsung Exynos GPIO bank register offsets. */
#define EXYNOS_GPIO_CON         0x00u   /* 4 bits per pin: 0=in, 1=out, 2..15=func */
#define EXYNOS_GPIO_DAT         0x04u   /* 1 bit per pin */
#define EXYNOS_GPIO_PUD         0x08u   /* 4 bits per pin on GS201: 0=none, 1=down, 3=up */
#define EXYNOS_GPIO_DRV         0x0cu   /* 4 bits per pin */

struct exynos_gpio_ctrl {
	uint64_t    pa;
	vm_offset_t va;
	uint32_t    phandle;
	const char *label;
};

struct exynos_gpio_bank {
	struct exynos_gpio_ctrl *parent;
	uint32_t                 bank_off;
	uint32_t                 phandle;
};

static struct exynos_gpio_ctrl egpio_ctrls[EXYNOS_GPIO_MAX_CTRL];
static uint32_t egpio_ctrl_count;
static struct exynos_gpio_bank egpio_banks[EXYNOS_GPIO_MAX_BANKS];
static uint32_t egpio_bank_count;

static vm_offset_t alive_d_va;
static vm_offset_t alive_va;

static inline uint32_t
egpio_r32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
egpio_w32(vm_offset_t addr, uint32_t v)
{
	*(volatile uint32_t *)addr = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
egpio_decode_pin(uint32_t pin, uint32_t *bank_off, uint32_t *bit)
{
	uint32_t off = (pin >> 4) & 0xfffu;
	uint32_t b   = pin & 0xfu;
	if (b >= 8u || (off & 3u) != 0u || off + 0x10u > EXYNOS_GPIO_MAP_SIZE) {
		return false;
	}
	*bank_off = off;
	*bit = b;
	return true;
}

static bool
egpio_ready(void *ctx)
{
	struct exynos_gpio_ctrl *c = (struct exynos_gpio_ctrl *)ctx;
	return c != NULL && c->va != 0;
}

static int
egpio_config(void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull,
    __unused uint32_t drive_ma, uint32_t func)
{
	struct exynos_gpio_ctrl *c = (struct exynos_gpio_ctrl *)ctx;
	uint32_t off = 0, bit = 0;
	if (c == NULL || c->va == 0 || !egpio_decode_pin(pin, &off, &bit)) {
		return EINVAL;
	}

	uint32_t shift4 = bit * 4u;
	uint32_t con_val = (func != 0u) ? (func & 0xfu) :
	    ((dir_flags & NAMI_GPIO_DIR_OUT) ? 1u : 0u);

	if (func == 0u && (dir_flags & NAMI_GPIO_DIR_OUT)) {
		uint32_t dat = egpio_r32(c->va + off + EXYNOS_GPIO_DAT);
		if (dir_flags & NAMI_GPIO_OUT_HIGH) {
			dat |= (1u << bit);
		} else {
			dat &= ~(1u << bit);
		}
		egpio_w32(c->va + off + EXYNOS_GPIO_DAT, dat);
	}

	uint32_t con = egpio_r32(c->va + off + EXYNOS_GPIO_CON);
	con = (con & ~(0xfu << shift4)) | (con_val << shift4);
	egpio_w32(c->va + off + EXYNOS_GPIO_CON, con);

	uint32_t pud_val = 0u;
	if (pull == NAMI_GPIO_PULL_DOWN) {
		pud_val = 1u;
	} else if (pull == NAMI_GPIO_PULL_UP) {
		pud_val = 3u;
	}
	uint32_t pud = egpio_r32(c->va + off + EXYNOS_GPIO_PUD);
	pud = (pud & ~(0xfu << shift4)) | (pud_val << shift4);
	egpio_w32(c->va + off + EXYNOS_GPIO_PUD, pud);
	return 0;
}

static int
egpio_read(void *ctx, uint32_t pin)
{
	struct exynos_gpio_ctrl *c = (struct exynos_gpio_ctrl *)ctx;
	uint32_t off = 0, bit = 0;
	if (c == NULL || c->va == 0 || !egpio_decode_pin(pin, &off, &bit)) {
		return -EINVAL;
	}
	return (int)((egpio_r32(c->va + off + EXYNOS_GPIO_DAT) >> bit) & 1u);
}

static int
egpio_write(void *ctx, uint32_t pin, int val)
{
	struct exynos_gpio_ctrl *c = (struct exynos_gpio_ctrl *)ctx;
	uint32_t off = 0, bit = 0;
	if (c == NULL || c->va == 0 || !egpio_decode_pin(pin, &off, &bit)) {
		return EINVAL;
	}
	uint32_t dat = egpio_r32(c->va + off + EXYNOS_GPIO_DAT);
	if (val) {
		dat |= (1u << bit);
	} else {
		dat &= ~(1u << bit);
	}
	egpio_w32(c->va + off + EXYNOS_GPIO_DAT, dat);
	return 0;
}

static int
egpio_get_info(void *ctx, uint32_t pin, struct nami_gpio_info *out)
{
	struct exynos_gpio_ctrl *c = (struct exynos_gpio_ctrl *)ctx;
	uint32_t off = 0, bit = 0;
	if (c == NULL || c->va == 0 || out == NULL || !egpio_decode_pin(pin, &off, &bit)) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	uint32_t con = egpio_r32(c->va + off + EXYNOS_GPIO_CON);
	uint32_t dat = egpio_r32(c->va + off + EXYNOS_GPIO_DAT);
	uint32_t lvl = (dat >> bit) & 1u;
	out->reg_pa    = c->pa + off;
	out->raw_cfg   = con;
	out->raw_io    = dat;
	out->in_val    = (uint8_t)lvl;
	out->out_val   = (uint8_t)lvl;
	out->is_output = (((con >> (bit * 4u)) & 0xfu) == 1u) ? 1u : 0u;
	return 0;
}

static const struct nami_gpio_ops exynos_gpio_ops = {
	NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
	.name     = "exynos-pinctrl",
	.ready    = egpio_ready,
	.config   = egpio_config,
	.read     = egpio_read,
	.write    = egpio_write,
	.get_info = egpio_get_info,
};

/*
 * Child-bank adapter: Exynos FDT `*-gpios = <&gpp24 3 flags>` references the
 * child bank phandle with a raw pin index 0..7. Map raw pin indices to the
 * parent controller's `(bank_off << 4) | bit` encoding transparently.
 */
static inline uint32_t
egpio_bank_encode_pin(const struct exynos_gpio_bank *b, uint32_t pin)
{
	return (pin < 8u) ? ((b->bank_off << 4) | pin) : pin;
}

static bool
egpio_bank_ready(void *ctx)
{
	struct exynos_gpio_bank *b = (struct exynos_gpio_bank *)ctx;
	return b != NULL && egpio_ready(b->parent);
}

static int
egpio_bank_config(void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull,
    uint32_t drive_ma, uint32_t func)
{
	struct exynos_gpio_bank *b = (struct exynos_gpio_bank *)ctx;
	if (b == NULL) {
		return EINVAL;
	}
	return egpio_config(b->parent, egpio_bank_encode_pin(b, pin),
	    dir_flags, pull, drive_ma, func);
}

static int
egpio_bank_read(void *ctx, uint32_t pin)
{
	struct exynos_gpio_bank *b = (struct exynos_gpio_bank *)ctx;
	if (b == NULL) {
		return -EINVAL;
	}
	return egpio_read(b->parent, egpio_bank_encode_pin(b, pin));
}

static int
egpio_bank_write(void *ctx, uint32_t pin, int val)
{
	struct exynos_gpio_bank *b = (struct exynos_gpio_bank *)ctx;
	if (b == NULL) {
		return EINVAL;
	}
	return egpio_write(b->parent, egpio_bank_encode_pin(b, pin), val);
}

static int
egpio_bank_get_info(void *ctx, uint32_t pin, struct nami_gpio_info *out)
{
	struct exynos_gpio_bank *b = (struct exynos_gpio_bank *)ctx;
	if (b == NULL) {
		return EINVAL;
	}
	return egpio_get_info(b->parent, egpio_bank_encode_pin(b, pin), out);
}

static const struct nami_gpio_ops exynos_gpio_bank_ops = {
	NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
	.name     = "exynos-pinctrl-bank",
	.ready    = egpio_bank_ready,
	.config   = egpio_bank_config,
	.read     = egpio_bank_read,
	.write    = egpio_bank_write,
	.get_info = egpio_bank_get_info,
};

static bool
egpio_want_child_bank(const char *nm)
{
	if (nm == NULL) {
		return false;
	}
	/* Peripheral-facing banks: PERIC1 (gpp20..27), PERIC0 hsi2c8 (gpp16), HSI2 (gph*), ALIVE keys/IRQs */
	return strncmp(nm, "gpp2", 4) == 0 ||
	    strcmp(nm, "gpp16") == 0 ||
	    strncmp(nm, "gph", 3) == 0 ||
	    strcmp(nm, "gpa7") == 0 ||
	    strcmp(nm, "gpa8") == 0 ||
	    strcmp(nm, "gpa10") == 0;
}

static void
egpio_register_child_banks(nami_fdt_node_t parent_node, struct exynos_gpio_ctrl *parent_ctrl)
{
	if (parent_ctrl == NULL) {
		return;
	}
	uint32_t bank_idx = 0u;
	for (nami_fdt_node_t ch = nami_fdt_first_child(parent_node);
	    ch != NAMI_FDT_NODE_INVALID;
	    ch = nami_fdt_next_sibling(ch)) {
		if (nami_fdt_get_prop(ch, "gpio-controller", NULL) == NULL) {
			continue;
		}
		uint32_t bank_off = bank_idx * EXYNOS_GPIO_BANK_STRIDE;
		bank_idx++;
		const char *nm = nami_fdt_node_name(ch);
		if (!egpio_want_child_bank(nm)) {
			continue;
		}
		uint32_t ph = 0u;
		if (!nami_fdt_get_u32(ch, "phandle", &ph) || ph == 0u) {
			continue;
		}
		if (egpio_bank_count >= EXYNOS_GPIO_MAX_BANKS) {
			break;
		}
		struct exynos_gpio_bank *b = &egpio_banks[egpio_bank_count++];
		b->parent   = parent_ctrl;
		b->bank_off = bank_off;
		b->phandle  = ph;
		/* pa=0 so parent controller keeps owning nami_gpio_find_by_pa(pa). */
		(void)nami_gpio_register_controller(&exynos_gpio_bank_ops, b, 0ULL, ph);
	}
}

static vm_offset_t
egpio_add_controller(uint64_t pa, uint32_t phandle, const char *label)
{
	if (pa == 0) {
		return 0;
	}
	for (uint32_t i = 0; i < egpio_ctrl_count; i++) {
		if (egpio_ctrls[i].pa == pa) {
			return egpio_ctrls[i].va;
		}
	}
	if (egpio_ctrl_count >= EXYNOS_GPIO_MAX_CTRL) {
		return 0;
	}
	vm_offset_t va = nami_kpi_io_map(pa, EXYNOS_GPIO_MAP_SIZE,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (va == 0) {
		return 0;
	}
	struct exynos_gpio_ctrl *c = &egpio_ctrls[egpio_ctrl_count++];
	c->pa      = pa;
	c->va      = va;
	c->phandle = phandle;
	c->label   = label;
	(void)nami_gpio_register_controller(&exynos_gpio_ops, c, pa, phandle);
	return va;
}

static bool
egpio_match_compatible(nami_fdt_node_t n)
{
	return nami_fdt_node_is_compatible(n, "google,gs201-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "google,gs101-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos850-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos7-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos5433-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos5420-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos4412-pinctrl") ||
	    nami_fdt_node_is_compatible(n, "samsung,exynos-pinctrl");
}

static bool
egpio_node_has_child(nami_fdt_node_t parent, const char *want)
{
	for (nami_fdt_node_t ch = nami_fdt_first_child(parent);
	    ch != NAMI_FDT_NODE_INVALID;
	    ch = nami_fdt_next_sibling(ch)) {
		const char *nm = nami_fdt_node_name(ch);
		if (nm != NULL && strcmp(nm, want) == 0) {
			return true;
		}
	}
	return false;
}

static void
exynos_gpio_init_early(void)
{
	if (nami_fdt_available()) {
		for (nami_fdt_node_t n = nami_fdt_root();
		    n != NAMI_FDT_NODE_INVALID;
		    n = nami_fdt_next_node(n, NULL)) {
			if (!nami_fdt_node_enabled(n) || !egpio_match_compatible(n)) {
				continue;
			}
			uint64_t pa = 0;
			if (!nami_fdt_get_reg(n, 0u, &pa, NULL) || pa == 0) {
				continue;
			}
			uint32_t phandle = 0u;
			(void)nami_fdt_get_u32(n, "phandle", &phandle);
			vm_offset_t va = egpio_add_controller(pa, phandle, nami_fdt_node_name(n));
			if (va == 0) {
				continue;
			}
			if (alive_d_va == 0 && egpio_node_has_child(n, "gpa10")) {
				alive_d_va = va;
			}
			if (alive_va == 0 && egpio_node_has_child(n, "gpa8")) {
				alive_va = va;
			}
		}
	}

	static const char *const keys[] = {
		"gpio_peric0",
		"gpio_peric1",
		"gpio_alive_d",
		"gpio_alive",
		"gpio_hsi2",
	};
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
		uint64_t pa = 0;
		if (!nami_board_prop_u64(keys[i], &pa) || pa == 0) {
			continue;
		}
		vm_offset_t va = egpio_add_controller(pa, 0u, keys[i]);
		if (alive_d_va == 0 && strcmp(keys[i], "gpio_alive_d") == 0) {
			alive_d_va = va;
		} else if (alive_va == 0 && strcmp(keys[i], "gpio_alive") == 0) {
			alive_va = va;
		}
	}

	/* Second pass: register key child gpio-controller bank phandles (e.g. gpp16, gpp24, gpp25). */
	if (nami_fdt_available()) {
		for (nami_fdt_node_t n = nami_fdt_root();
		    n != NAMI_FDT_NODE_INVALID;
		    n = nami_fdt_next_node(n, NULL)) {
			if (!nami_fdt_node_enabled(n) || !egpio_match_compatible(n)) {
				continue;
			}
			uint64_t pa = 0;
			if (!nami_fdt_get_reg(n, 0u, &pa, NULL) || pa == 0) {
				continue;
			}
			for (uint32_t i = 0; i < egpio_ctrl_count; i++) {
				if (egpio_ctrls[i].pa == pa) {
					egpio_register_child_banks(n, &egpio_ctrls[i]);
					break;
				}
			}
		}
	}

	if (egpio_ctrl_count > 0) {
		printf("NAMI EXYNOS GPIO: registered %u pinctrl block(s) + %u child bank(s) (alive_d=%d alive=%d)\n",
		    egpio_ctrl_count, egpio_bank_count, alive_d_va != 0 ? 1 : 0, alive_va != 0 ? 1 : 0);
	}
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-gpio", exynos_gpio_init_early);

/* --- Physical key poller (Power gpa10-0, VolDown gpa10-1, VolUp gpa8-5) --- */

static void
exynos_keys_thread(__unused void *arg, __unused wait_result_t wr)
{
	/* Key IDs match SweetHID.cpp: 0=Power, 1=VolUp, 2=VolDown. */
	struct {
		const char *name;
		int         hid_key;
		vm_offset_t base;
		uint32_t    bank_off;
		uint32_t    bit;
		bool        down;
	} keys[3] = {
		{ "power",    0, alive_d_va, 0xe0u, 0u, false },
		{ "vol_up",   1, alive_va,   0x40u, 5u, false },
		{ "vol_down", 2, alive_d_va, 0xe0u, 1u, false },
	};

	for (unsigned i = 0; i < 3u; i++) {
		if (keys[i].base != 0) {
			uint32_t dat = egpio_r32(keys[i].base + keys[i].bank_off + EXYNOS_GPIO_DAT);
			keys[i].down = (((dat >> keys[i].bit) & 1u) == 0u);
		}
	}

	for (;;) {
		for (unsigned i = 0; i < 3u; i++) {
			if (keys[i].base == 0) {
				continue;
			}
			uint32_t dat = egpio_r32(keys[i].base + keys[i].bank_off + EXYNOS_GPIO_DAT);
			bool down = (((dat >> keys[i].bit) & 1u) == 0u);
			if (down != keys[i].down) {
				keys[i].down = down;
				printf("NAMI EXYNOS KEYS: %s %s\n", keys[i].name, down ? "down" : "up");
				nami_hid_key_phys(keys[i].hid_key, down ? 1 : 0);
			}
		}
		nami_kpi_sleep_ms(20u);
	}
}

static void
exynos_keys_start(void)
{
	if (alive_d_va == 0 && alive_va == 0) {
		return;
	}
	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(exynos_keys_thread, NULL, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
}

NAMI_STARTUP_ENTRY(35u, "exynos-keys", exynos_keys_start);

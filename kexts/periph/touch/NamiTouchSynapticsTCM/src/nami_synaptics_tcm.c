/*
 * nami_synaptics_tcm.c — Portable Synaptics TCM v1 (S3908) SPI touchscreen
 * driver (Google Pixel 7 Pro / cheetah; SYS-78).
 *
 * Adapted from hackios-cheetah-27.2 (`drivers/board/lynx_touch.c` [APSL-2.0] &
 * `lynxld/touch_up.c` [MIT]). Talks exclusively through core/nami_bus.h
 * (`nami_vreg_enable`, `nami_spi_*`, `nami_gpio_*`) and posts multi-touch
 * contacts directly to `nami_hid_touch_phys()` with zero SoC kext dependencies.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/systm.h>

#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

extern void nami_hid_touch_phys(int finger, int down, int x, int y, uint64_t stamp);

#define SYNA_MARKER             0xa5u
#define SYNA_CMD_IDENTIFY       0x02u
#define SYNA_CMD_ENABLE_REPORT  0x05u
#define SYNA_CMD_GET_APP_INFO   0x20u
#define SYNA_CMD_SET_TOUCH_CFG  0x26u
#define SYNA_STATUS_OK          0x01u
#define SYNA_STATUS_CONTINUED   0x03u
#define SYNA_REPORT_IDENTIFY    0x10u
#define SYNA_REPORT_TOUCH       0x11u

#define SYNA_MAX_CONTACTS       10u
#define SYNA_RST_PIN            ((0x60u << 4) | 2u) /* PERIC1 gpp23-2 */
#define SYNA_IRQ_PIN            ((0x20u << 4) | 0u) /* ALIVE  gpa7-0  */

static struct {
	nami_spi_bus_t   *spi;
	nami_gpio_ctrl_t *gpio_rst_ctrl;
	nami_gpio_ctrl_t *gpio_irq_ctrl;
	uint32_t          max_x;
	uint32_t          max_y;
	uint32_t          panel_w;
	uint32_t          panel_h;
	struct {
		bool down;
		bool seen;
		int  x;
		int  y;
	} contacts[SYNA_MAX_CONTACTS];
} stcm;

static uint8_t syna_tx[264];
static uint8_t syna_rx[264];

static bool
syna_irq_low(void)
{
	if (stcm.gpio_irq_ctrl == NULL) {
		return true;
	}
	return nami_gpio_ctrl_read(stcm.gpio_irq_ctrl, SYNA_IRQ_PIN) == 0;
}

static void
syna_hw_reset(void)
{
	if (stcm.gpio_rst_ctrl == NULL) {
		return;
	}
	(void)nami_gpio_ctrl_config(stcm.gpio_rst_ctrl, SYNA_RST_PIN,
	    NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_LOW, NAMI_GPIO_PULL_NONE, 0u, 0u);
	nami_kpi_sleep_ms(20u);
	(void)nami_gpio_ctrl_write(stcm.gpio_rst_ctrl, SYNA_RST_PIN, 1);
	nami_kpi_sleep_ms(200u);
}

static bool
syna_read_msg(uint8_t *code_out, uint8_t *payload, uint32_t payload_cap, uint32_t *len_out)
{
	const uint32_t first_read = 64u;
	memset(syna_tx, 0xff, first_read);
	if (nami_spi_xfer(stcm.spi, syna_tx, syna_rx, first_read, 0u) != 0) {
		return false;
	}
	if (syna_rx[0] != SYNA_MARKER) {
		return false;
	}
	uint8_t code = syna_rx[1];
	uint32_t len = (uint32_t)syna_rx[2] | ((uint32_t)syna_rx[3] << 8);
	if (code == 0x00u || code == 0xffu) {
		return false;
	}

	uint32_t got = 0;
	if (len > 0u && len < 4096u) {
		uint32_t in_first = first_read - 4u;
		uint32_t copy1 = (len < in_first) ? len : in_first;
		if (payload != NULL && copy1 > 0u) {
			uint32_t n = (copy1 > payload_cap) ? payload_cap : copy1;
			memcpy(payload, syna_rx + 4u, n);
			got = n;
		}
		if (len > in_first) {
			uint32_t rem = len - in_first;
			uint32_t chunk = (2u + rem + 1u) > 260u ? 260u : (2u + rem + 1u);
			nami_kpi_delay_us(100u);
			memset(syna_tx, 0xff, chunk);
			if (nami_spi_xfer(stcm.spi, syna_tx, syna_rx, chunk, 0u) == 0 &&
			    syna_rx[0] == SYNA_MARKER && syna_rx[1] == SYNA_STATUS_CONTINUED) {
				uint32_t avail = chunk - 2u;
				uint32_t copy2 = (rem < avail) ? rem : avail;
				if (payload != NULL && got < payload_cap) {
					uint32_t n = (copy2 > payload_cap - got) ? (payload_cap - got) : copy2;
					memcpy(payload + got, syna_rx + 2u, n);
					got += n;
				}
			}
		}
	}
	if (code_out != NULL) {
		*code_out = code;
	}
	if (len_out != NULL) {
		*len_out = got;
	}
	return true;
}

static bool
syna_send_cmd(uint8_t cmd, const uint8_t *arg, uint16_t arg_len,
    uint8_t *resp, uint32_t resp_cap, uint32_t *resp_len)
{
	uint8_t tx[64];
	if ((size_t)(3u + arg_len) > sizeof(tx)) {
		return false;
	}
	tx[0] = cmd;
	tx[1] = (uint8_t)(arg_len & 0xffu);
	tx[2] = (uint8_t)(arg_len >> 8);
	if (arg_len > 0u && arg != NULL) {
		memcpy(tx + 3u, arg, arg_len);
	}
	if (nami_spi_xfer(stcm.spi, tx, NULL, (size_t)(3u + arg_len), 0u) != 0) {
		return false;
	}
	for (int tries = 0; tries < 40; tries++) {
		uint8_t code = 0;
		uint32_t len = 0;
		nami_kpi_sleep_ms(5u);
		if (!syna_read_msg(&code, resp, resp_cap, &len)) {
			continue;
		}
		if (code == SYNA_STATUS_OK) {
			if (resp_len != NULL) {
				*resp_len = len;
			}
			return true;
		}
		if (code < 0x10u && code != SYNA_STATUS_CONTINUED) {
			printf("NAMI SYNA TCM: cmd %#x returned status %#x\n", cmd, code);
			return false;
		}
	}
	return false;
}

static bool
syna_probe(void)
{
	uint8_t buf[64];
	uint32_t len = 0;
	uint8_t code = 0;

	/* Drain any pending boot-up REPORT_IDENTIFY. */
	for (int i = 0; i < 4; i++) {
		if (syna_read_msg(&code, buf, sizeof(buf), &len) && code == SYNA_REPORT_IDENTIFY) {
			break;
		}
		nami_kpi_sleep_ms(5u);
	}

	if (!syna_send_cmd(SYNA_CMD_IDENTIFY, NULL, 0u, buf, sizeof(buf), &len) || len < 4u) {
		return false;
	}
	printf("NAMI SYNA TCM: identified ver=%u mode=%#x part=\"%.16s\"\n",
	    buf[0], buf[1], len >= 18u ? (const char *)(buf + 2u) : "");

	if (syna_send_cmd(SYNA_CMD_GET_APP_INFO, NULL, 0u, buf, sizeof(buf), &len) && len >= 36u) {
		uint16_t mx = (uint16_t)((uint16_t)buf[32] | ((uint16_t)buf[33] << 8));
		uint16_t my = (uint16_t)((uint16_t)buf[34] | ((uint16_t)buf[35] << 8));
		if (mx >= 720u && mx <= 4096u && my >= 1280u && my <= 8192u) {
			stcm.max_x = mx;
			stcm.max_y = my;
		}
	}

	/* Fixed 5-byte-per-active-object report: [id:4 | class:4, x:16, y:16]. */
	static const uint8_t report_cfg[] = {
		0x01u,          /* TOUCH_REPORT_FOREACH_ACTIVE_OBJECT */
		0x06u, 4u,      /* OBJECT_N_INDEX (4 bits) */
		0x07u, 4u,      /* OBJECT_N_CLASSIFICATION (4 bits) */
		0x08u, 16u,     /* OBJECT_N_X_POSITION (16 bits) */
		0x09u, 16u,     /* OBJECT_N_Y_POSITION (16 bits) */
		0x03u,          /* TOUCH_REPORT_FOREACH_END */
		0x00u,          /* TOUCH_REPORT_END */
	};
	(void)syna_send_cmd(SYNA_CMD_SET_TOUCH_CFG, report_cfg, sizeof(report_cfg), buf, sizeof(buf), &len);
	uint8_t rep_id = SYNA_REPORT_TOUCH;
	(void)syna_send_cmd(SYNA_CMD_ENABLE_REPORT, &rep_id, 1u, buf, sizeof(buf), &len);
	printf("NAMI SYNA TCM: active sensor=%ux%u panel=%ux%u\n",
	    stcm.max_x, stcm.max_y, stcm.panel_w, stcm.panel_h);
	return true;
}

static void
syna_poll_once(void)
{
	uint8_t payload[256];
	uint8_t code = 0;
	uint32_t len = 0;
	if (!syna_read_msg(&code, payload, sizeof(payload), &len) || code != SYNA_REPORT_TOUCH) {
		return;
	}

	uint64_t stamp = mach_absolute_time();
	for (uint32_t i = 0; i < SYNA_MAX_CONTACTS; i++) {
		stcm.contacts[i].seen = false;
	}

	uint32_t count = len / 5u;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *t = payload + 5u * i;
		uint32_t id  = t[0] & 0x0fu;
		uint32_t cls = t[0] >> 4;
		uint32_t rx  = (uint32_t)t[1] | ((uint32_t)t[2] << 8);
		uint32_t ry  = (uint32_t)t[3] | ((uint32_t)t[4] << 8);
		if (id >= SYNA_MAX_CONTACTS || cls == 0u || cls == 6u) {
			continue;
		}
		int px = (int)((rx * stcm.panel_w) / stcm.max_x);
		int py = (int)((ry * stcm.panel_h) / stcm.max_y);
		if (px >= (int)stcm.panel_w) px = (int)stcm.panel_w - 1;
		if (py >= (int)stcm.panel_h) py = (int)stcm.panel_h - 1;

		stcm.contacts[id].seen = true;
		if (!stcm.contacts[id].down || stcm.contacts[id].x != px || stcm.contacts[id].y != py) {
			nami_hid_touch_phys((int)id, 1, px, py, stamp);
		}
		stcm.contacts[id].down = true;
		stcm.contacts[id].x    = px;
		stcm.contacts[id].y    = py;
	}

	for (uint32_t id = 0; id < SYNA_MAX_CONTACTS; id++) {
		if (stcm.contacts[id].down && !stcm.contacts[id].seen) {
			stcm.contacts[id].down = false;
			nami_hid_touch_phys((int)id, 0, stcm.contacts[id].x, stcm.contacts[id].y, stamp);
		}
	}
}

static bool
syna_any_down(void)
{
	for (uint32_t i = 0; i < SYNA_MAX_CONTACTS; i++) {
		if (stcm.contacts[i].down) {
			return true;
		}
	}
	return false;
}

static uint64_t
syna_fdt_gpio_ctrl_pa(nami_fdt_node_t tn, const char *prop_name)
{
	uint32_t ph = 0u;
	if (!nami_fdt_get_u32_index(tn, prop_name, 0u, &ph) || ph == 0u) {
		return 0;
	}
	nami_fdt_node_t ctrl = nami_fdt_find_phandle(ph);
	if (ctrl == NAMI_FDT_NODE_INVALID) {
		return 0;
	}
	uint64_t pa = 0;
	if (nami_fdt_get_reg(ctrl, 0u, &pa, NULL) && pa != 0) {
		return pa;
	}
	nami_fdt_node_t parent = nami_fdt_parent(ctrl);
	if (parent != NAMI_FDT_NODE_INVALID && nami_fdt_get_reg(parent, 0u, &pa, NULL)) {
		return pa;
	}
	return 0;
}

static void
syna_touch_thread(__unused void *arg, __unused wait_result_t wr)
{
	/* Power up S3908 rails through core/nami_bus.h (`nami_vreg_enable`). */
	(void)nami_vreg_enable("vdd_ts", 1800u);
	nami_kpi_sleep_ms(3u);
	(void)nami_vreg_enable("avdd_ts", 3300u);
	nami_kpi_sleep_ms(15u);

	uint64_t spi_pa = 0, peric1_pa = 0, alive_pa = 0;
	if (nami_fdt_available()) {
		nami_fdt_node_t tn = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "synaptics,tcm-spi");
		if (tn != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(tn)) {
			nami_fdt_node_t parent = nami_fdt_parent(tn);
			if (parent != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_reg(parent, 0, &spi_pa, NULL);
			}
			peric1_pa = syna_fdt_gpio_ctrl_pa(tn, "synaptics,reset-gpio");
			alive_pa  = syna_fdt_gpio_ctrl_pa(tn, "synaptics,irq-gpio");
		}
	}
	if (spi_pa == 0) {
		(void)nami_board_prop_u64("touch_spi", &spi_pa);
	}
	if (peric1_pa == 0) {
		(void)nami_board_prop_u64("gpio_peric1", &peric1_pa);
	}
	if (alive_pa == 0) {
		(void)nami_board_prop_u64("gpio_alive", &alive_pa);
	}

	stcm.spi = nami_spi_open_by_fdt_pa(spi_pa, 0u, 10000000u, 0u);
	if (stcm.spi == NULL) {
		printf("NAMI SYNA TCM: SPI bus %#llx unavailable, exiting\n", (unsigned long long)spi_pa);
		return;
	}
	if (peric1_pa != 0) {
		stcm.gpio_rst_ctrl = nami_gpio_find_by_pa(peric1_pa);
	}
	if (alive_pa != 0) {
		stcm.gpio_irq_ctrl = nami_gpio_find_by_pa(alive_pa);
	}

	uint64_t fb_pa = 0;
	uint32_t fb_w = 0, fb_h = 0, fb_stride = 0;
	(void)nami_board_boot_video(&fb_pa, &fb_w, &fb_h, &fb_stride);
	stcm.panel_w = fb_w ? fb_w : 1440u;
	stcm.panel_h = fb_h ? fb_h : 3120u;
	stcm.max_x   = stcm.panel_w;
	stcm.max_y   = stcm.panel_h;

	bool ok = false;
	for (int attempt = 0; attempt < 3; attempt++) {
		syna_hw_reset();
		if (syna_probe()) {
			ok = true;
			break;
		}
	}
	if (!ok) {
		printf("NAMI SYNA TCM: Synaptics S3908 did not answer after 3 resets\n");
		return;
	}

	uint32_t idle = 0;
	for (;;) {
		if (syna_irq_low() || syna_any_down()) {
			idle = 0u;
			syna_poll_once();
			nami_kpi_sleep_ms(8u);
		} else {
			if (++idle >= 10u) {
				idle = 0u;
				syna_poll_once();
			}
			nami_kpi_sleep_ms(16u);
		}
	}
}

static void
nami_synaptics_tcm_start(void)
{
	bool present = false;
	if (nami_fdt_available()) {
		if (nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "synaptics,tcm-spi") != NAMI_FDT_NODE_INVALID) {
			present = true;
		}
	}
	if (!present) {
		uint64_t pa = 0;
		if (nami_board_prop_u64("touch_spi", &pa) && pa != 0) {
			present = true;
		}
	}
	if (!present) {
		return;
	}
	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(syna_touch_thread, NULL, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
}

NAMI_STARTUP_ENTRY(40u, "touch-synaptics-tcm", nami_synaptics_tcm_start);

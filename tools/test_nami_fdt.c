/*
 * test_nami_fdt.c — Standalone host unit test harness for core/nami_fdt.{c,h}
 * and optional qcom/nami_qcom_fdt.c (SYS-13, SYS-19).
 *
 * Build modes:
 *   1. Generic mode (-DNAMI_FDT_TEST_GENERIC=1, linked with core/nami_fdt.c only):
 *      Verifies vendor-neutral FDT parsing, GIC SPI/PPI, generic regulator bounds,
 *      generic ARM/DT board keys, and graceful no-crash handling of Qualcomm DT nodes.
 *   2. Qualcomm mode (default, linked with core/nami_fdt.c + qcom/nami_qcom_fdt.c):
 *      Registers Qualcomm FDT extensions via nami_qcom_fdt_register() and verifies
 *      PDC IRQ translation, RPMh downstream/upstream regulators, and full board-schema
 *      resolution (122/135 parity on Pixel 5 DTB).
 *
 * Usage:
 *   test_nami_fdt --self-test         Run built-in parser/primitive/fuzz tests
 *   test_nami_fdt --dump <file.dtb>   Dump FDT metadata and all resolved NAMI_{PA,IRQ,STREAM} keys
 */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NAMI_FDT_WITH_BOARD_SCHEMA 1
#include "nami_fdt.h"

#ifndef NAMI_FDT_TEST_GENERIC
extern void nami_qcom_fdt_register(void);
#endif

static const char *const kPaNames[NAMI_PA_COUNT] = {
#define X(name, prop, val) [NAMI_PA_##name] = prop,
	NAMI_PA_LIST(X)
#undef X
};

static const char *const kIrqNames[NAMI_IRQ_COUNT] = {
#define X(name, prop, val) [NAMI_IRQ_##name] = prop,
	NAMI_IRQ_LIST(X)
#undef X
};

static const char *const kStreamNames[NAMI_STREAM_COUNT] = {
#define X(name, prop, sid, mask) [NAMI_STREAM_##name] = prop,
	NAMI_STREAM_LIST(X)
#undef X
};

/* --- Minimal FDT builder for deterministic unit tests --- */

struct fdt_buf {
	uint8_t *data;
	size_t len;
	size_t cap;
};

static void
buf_append(struct fdt_buf *b, const void *p, size_t n)
{
	if (b->len + n > b->cap) {
		b->cap = (b->cap ? b->cap * 2 : 1024) + n;
		b->data = (uint8_t *)realloc(b->data, b->cap);
		assert(b->data != NULL);
	}
	memcpy(b->data + b->len, p, n);
	b->len += n;
}

static void
buf_u32(struct fdt_buf *b, uint32_t v)
{
	uint8_t be[4] = {
		(uint8_t)(v >> 24), (uint8_t)(v >> 16),
		(uint8_t)(v >> 8),  (uint8_t)v
	};
	buf_append(b, be, 4);
}

static void
buf_pad4(struct fdt_buf *b)
{
	static const uint8_t z[4] = { 0, 0, 0, 0 };
	size_t rem = b->len & 3;
	if (rem) {
		buf_append(b, z, 4 - rem);
	}
}

struct fdt_builder {
	struct fdt_buf st;
	struct fdt_buf str;
};

static uint32_t
fb_str(struct fdt_builder *fb, const char *s)
{
	size_t off = fb->str.len;
	buf_append(&fb->str, s, strlen(s) + 1);
	return (uint32_t)off;
}

static void
fb_begin(struct fdt_builder *fb, const char *name)
{
	buf_u32(&fb->st, 1U);
	buf_append(&fb->st, name, strlen(name) + 1);
	buf_pad4(&fb->st);
}

static void
fb_end(struct fdt_builder *fb)
{
	buf_u32(&fb->st, 2U);
}

static void
fb_nop(struct fdt_builder *fb)
{
	buf_u32(&fb->st, 4U);
}

static void
fb_prop_bytes(struct fdt_builder *fb, const char *name, const void *val, uint32_t len)
{
	buf_u32(&fb->st, 3U);
	buf_u32(&fb->st, len);
	buf_u32(&fb->st, fb_str(fb, name));
	if (len > 0) {
		buf_append(&fb->st, val, len);
		buf_pad4(&fb->st);
	}
}

static void
fb_prop_u32s(struct fdt_builder *fb, const char *name, const uint32_t *vals, uint32_t n)
{
	struct fdt_buf tmp = { 0 };
	for (uint32_t i = 0; i < n; i++) {
		buf_u32(&tmp, vals[i]);
	}
	fb_prop_bytes(fb, name, tmp.data, (uint32_t)tmp.len);
	free(tmp.data);
}

static void
fb_prop_str(struct fdt_builder *fb, const char *name, const char *val)
{
	fb_prop_bytes(fb, name, val, (uint32_t)(strlen(val) + 1));
}

static uint8_t *
fb_finish(struct fdt_builder *fb, size_t *out_len)
{
	buf_u32(&fb->st, 9U); /* FDT_END */
	uint32_t hdr_sz = 40U;
	uint32_t rsv_sz = 16U;
	uint32_t off_rsv = hdr_sz;
	uint32_t off_struct = off_rsv + rsv_sz;
	uint32_t off_strings = off_struct + (uint32_t)fb->st.len;
	uint32_t total = off_strings + (uint32_t)fb->str.len;

	struct fdt_buf out = { 0 };
	buf_u32(&out, 0xd00dfeedU);
	buf_u32(&out, total);
	buf_u32(&out, off_struct);
	buf_u32(&out, off_strings);
	buf_u32(&out, off_rsv);
	buf_u32(&out, 17U);
	buf_u32(&out, 16U);
	buf_u32(&out, 0U);
	buf_u32(&out, (uint32_t)fb->str.len);
	buf_u32(&out, (uint32_t)fb->st.len);
	for (int i = 0; i < 4; i++) {
		buf_u32(&out, 0U);
	}
	buf_append(&out, fb->st.data, fb->st.len);
	buf_append(&out, fb->str.data, fb->str.len);
	*out_len = out.len;
	free(fb->st.data);
	free(fb->str.data);
	return out.data;
}

static void
test_primitives(void)
{
	struct fdt_builder fb = { 0 };
	uint32_t v1[] = { 1 }, v2[] = { 2 }, v3[] = { 3 }, v0[] = { 0 };

	fb_begin(&fb, "");
	fb_prop_str(&fb, "model", "Test NamiOS Board");
	const char root_compat[] = "test,board\0qcom,sm7250";
	fb_prop_bytes(&fb, "compatible", root_compat, sizeof(root_compat));
	fb_prop_u32s(&fb, "#address-cells", v2, 1);
	fb_prop_u32s(&fb, "#size-cells", v2, 1);
	uint32_t gic_ph[] = { 1 };
	fb_prop_u32s(&fb, "interrupt-parent", gic_ph, 1);

	/* /aliases */
	fb_begin(&fb, "aliases");
	fb_prop_str(&fb, "serial0", "/soc/uart@9000");
	fb_end(&fb);

	/* /chosen/framebuffer (generic simple-framebuffer) */
	fb_begin(&fb, "chosen");
	fb_prop_u32s(&fb, "#address-cells", v2, 1);
	fb_prop_u32s(&fb, "#size-cells", v2, 1);
	fb_prop_bytes(&fb, "ranges", NULL, 0);
	fb_begin(&fb, "framebuffer@9c000000");
	fb_prop_str(&fb, "compatible", "simple-framebuffer");
	uint32_t fb_reg[] = { 0, 0x9c000000, 0, 0x02400000 };
	fb_prop_u32s(&fb, "reg", fb_reg, 4);
	fb_end(&fb);
	fb_end(&fb);

	/* /soc with non-zero ranges offset (+0x1000000) */
	fb_begin(&fb, "soc");
	fb_prop_u32s(&fb, "#address-cells", v1, 1);
	fb_prop_u32s(&fb, "#size-cells", v1, 1);
	uint32_t ranges[] = { 0x0, 0x0, 0x01000000, 0x20000000 };
	fb_prop_u32s(&fb, "ranges", ranges, 4);

	/* GIC */
	fb_begin(&fb, "intc@1000");
	fb_prop_u32s(&fb, "phandle", gic_ph, 1);
	fb_prop_u32s(&fb, "#interrupt-cells", v3, 1);
	fb_end(&fb);

	/* Generic ARM arch timer-mem with GIC PPI & SPI */
	fb_begin(&fb, "timer@17c20000");
	fb_prop_str(&fb, "compatible", "arm,armv7-timer-mem");
	uint32_t tmr_reg[] = { 0x16c20000, 0x1000 };
	fb_prop_u32s(&fb, "reg", tmr_reg, 2);
	uint32_t tmr_irq[] = { 0, 8, 4 }; /* GIC SPI 8 -> INTID 40 */
	fb_prop_u32s(&fb, "interrupts", tmr_irq, 3);
	fb_end(&fb);

	/* PDC with qcom,pdc-ranges: pin 0..41 -> SPI 480..521 */
	uint32_t pdc_ph[] = { 2 };
	fb_begin(&fb, "pdc@2000");
	fb_prop_u32s(&fb, "phandle", pdc_ph, 1);
	fb_prop_u32s(&fb, "#interrupt-cells", v2, 1);
	uint32_t pdc_r[] = { 0, 480, 42, 42, 612, 28 };
	fb_prop_u32s(&fb, "qcom,pdc-ranges", pdc_r, 6);
	fb_end(&fb);

	/* GPIO controller */
	uint32_t gpio_ph[] = { 3 };
	fb_begin(&fb, "pinctrl@3000");
	fb_prop_u32s(&fb, "phandle", gpio_ph, 1);
	fb_prop_u32s(&fb, "#gpio-cells", v2, 1);
	fb_end(&fb);

	/* Disabled node should be skipped */
	fb_begin(&fb, "uart@8000");
	fb_prop_str(&fb, "compatible", "test,uart");
	fb_prop_str(&fb, "status", "disabled");
	uint32_t reg_dis[] = { 0x8000, 0x1000 };
	fb_prop_u32s(&fb, "reg", reg_dis, 2);
	fb_end(&fb);

	/* Enabled UART using interrupts-extended (PDC pin 1 -> 513, GIC SPI 606 -> 638, GIC PPI 14 -> 30) */
	fb_begin(&fb, "uart@9000");
	fb_nop(&fb);
	fb_prop_str(&fb, "compatible", "test,uart");
	fb_prop_str(&fb, "status", "okay");
	uint32_t reg_ok[] = { 0x9000, 0x1000, 0xa000, 0x200 };
	fb_prop_u32s(&fb, "reg", reg_ok, 4);
	const char rnames[] = "main\0aux";
	fb_prop_bytes(&fb, "reg-names", rnames, sizeof(rnames));
	uint32_t irq_ext[] = { 2, 1, 4, 1, 0, 606, 4, 1, 1, 14, 4 };
	fb_prop_u32s(&fb, "interrupts-extended", irq_ext, 11);
	const char inames[] = "pdc_wake\0uart_irq\0ppi_irq";
	fb_prop_bytes(&fb, "interrupt-names", inames, sizeof(inames));
	uint32_t gpios[] = { 3, 42, 1, 3, 99, 0 };
	fb_prop_u32s(&fb, "reset-gpios", gpios, 6);
	uint32_t opp_ph[] = { 10 };
	fb_prop_u32s(&fb, "operating-points-v2", opp_ph, 1);
	uint32_t vdd_ph[] = { 20 }, vdd2_ph[] = { 21 }, vgen_ph[] = { 22 }, varc_ph[] = { 23 }, vinit_ph[] = { 24 };
	fb_prop_u32s(&fb, "vdd-supply", vdd_ph, 1);
	fb_prop_u32s(&fb, "vdd2-supply", vdd2_ph, 1);
	fb_prop_u32s(&fb, "generic-supply", vgen_ph, 1);
	fb_prop_u32s(&fb, "arc-supply", varc_ph, 1);
	fb_prop_u32s(&fb, "init-supply", vinit_ph, 1);
	fb_end(&fb);

	/* Generic regulator (standard DT regulator-name + min/max microvolt) */
	fb_begin(&fb, "regulator-3v3");
	fb_prop_u32s(&fb, "phandle", vgen_ph, 1);
	fb_prop_str(&fb, "regulator-name", "vdd_3v3");
	uint32_t v33[] = { 3300000 };
	fb_prop_u32s(&fb, "regulator-min-microvolt", v33, 1);
	fb_prop_u32s(&fb, "regulator-max-microvolt", v33, 1);
	fb_end(&fb);

	/* Downstream Android RPMh regulator (qcom,resource-name on parent) */
	fb_begin(&fb, "rpmh-regulator-ldoa5");
	fb_prop_str(&fb, "compatible", "qcom,rpmh-vrm-regulator");
	fb_prop_str(&fb, "qcom,resource-name", "ldoa5");
	fb_begin(&fb, "regulator-pm8150-l5");
	fb_prop_u32s(&fb, "phandle", vdd_ph, 1);
	uint32_t l5_min[] = { 720000 }, l5_max[] = { 1056000 };
	fb_prop_u32s(&fb, "regulator-min-microvolt", l5_min, 1);
	fb_prop_u32s(&fb, "regulator-max-microvolt", l5_max, 1);
	fb_end(&fb);
	fb_end(&fb);

	/* Downstream Android RPMh ARC regulator (qcom,resource-name, no microvolt bounds) */
	fb_begin(&fb, "rpmh-regulator-cx");
	fb_prop_str(&fb, "compatible", "qcom,rpmh-arc-regulator");
	fb_prop_str(&fb, "qcom,resource-name", "cx.lvl");
	fb_begin(&fb, "regulator-cx-lvl");
	fb_prop_u32s(&fb, "phandle", varc_ph, 1);
	fb_end(&fb);
	fb_end(&fb);

	/* Downstream Android regulator using qcom,init-voltage only */
	fb_begin(&fb, "rpmh-regulator-ldoc3");
	fb_prop_str(&fb, "compatible", "qcom,rpmh-vrm-regulator");
	fb_prop_str(&fb, "qcom,resource-name", "ldoc3");
	fb_begin(&fb, "regulator-pm8150l-l3");
	fb_prop_u32s(&fb, "phandle", vinit_ph, 1);
	uint32_t init_uv[] = { 1200000 };
	fb_prop_u32s(&fb, "qcom,init-voltage", init_uv, 1);
	fb_end(&fb);
	fb_end(&fb);

	/* Upstream Linux RPMh regulator (qcom,pmic-id on parent + smps4 child) */
	fb_begin(&fb, "pm8150-rpmh-regulators");
	fb_prop_str(&fb, "qcom,pmic-id", "a");
	fb_begin(&fb, "smps4");
	fb_prop_u32s(&fb, "phandle", vdd2_ph, 1);
	uint32_t s4_uv[] = { 1800000 };
	fb_prop_u32s(&fb, "regulator-min-microvolt", s4_uv, 1);
	fb_prop_u32s(&fb, "regulator-max-microvolt", s4_uv, 1);
	fb_end(&fb);
	fb_end(&fb);

	/* I2C bus with child slave address */
	fb_begin(&fb, "i2c@b000");
	fb_prop_u32s(&fb, "#address-cells", v1, 1);
	fb_prop_u32s(&fb, "#size-cells", v0, 1);
	uint32_t i2c_reg[] = { 0xb000, 0x4000 };
	fb_prop_u32s(&fb, "reg", i2c_reg, 2);
	fb_begin(&fb, "codec@40");
	fb_prop_str(&fb, "compatible", "cirrus,cs35l41");
	uint32_t slave[] = { 0x40 };
	fb_prop_u32s(&fb, "reg", slave, 1);
	fb_end(&fb);
	fb_end(&fb);

	/* OPP table */
	fb_begin(&fb, "opp-table");
	fb_prop_u32s(&fb, "phandle", opp_ph, 1);
	fb_begin(&fb, "opp-300000000");
	uint32_t hz0[] = { 0, 300000000 }, uv0[] = { 650000 }, lv0[] = { 64 };
	fb_prop_u32s(&fb, "opp-hz", hz0, 2);
	fb_prop_u32s(&fb, "opp-microvolt", uv0, 1);
	fb_prop_u32s(&fb, "opp-level", lv0, 1);
	fb_end(&fb);
	fb_begin(&fb, "opp-1804800000");
	uint32_t hz1[] = { 0, 1804800000 }, uv1[] = { 920000 }, lv1[] = { 256 };
	fb_prop_u32s(&fb, "opp-hz", hz1, 2);
	fb_prop_u32s(&fb, "opp-microvolt", uv1, 1);
	fb_prop_u32s(&fb, "opp-level", lv1, 1);
	fb_end(&fb);
	fb_end(&fb);

	/* Qualcomm-only node (qcom,ipcc) to verify generic mode ignores it cleanly */
	fb_begin(&fb, "ipcc@408000");
	fb_prop_str(&fb, "compatible", "qcom,ipcc");
	uint32_t ipcc_reg[] = { 0x408000, 0x1000 };
	fb_prop_u32s(&fb, "reg", ipcc_reg, 2);
	fb_end(&fb);

	fb_end(&fb); /* /soc */

	/* SYS-62: the same compatible and name prefix under two different parents */
	for (int i = 0; i < 2; i++) {
		fb_begin(&fb, i == 0 ? "bus-a" : "bus-b");
		fb_begin(&fb, i == 0 ? "multi@0" : "multi@1");
		fb_prop_str(&fb, "compatible", "test,multi");
		fb_end(&fb);
		fb_end(&fb);
	}
	fb_end(&fb); /* / */

	size_t dtb_len = 0;
	uint8_t *dtb = fb_finish(&fb, &dtb_len);

	assert(nami_fdt_init_blob(dtb, dtb_len));
	assert(nami_fdt_available());
	assert(nami_fdt_size() == dtb_len);
	assert(strcmp(nami_fdt_model(), "Test NamiOS Board") == 0);
	assert(strcmp(nami_fdt_compatible(), "test,board") == 0);

	/* Alias + disabled skipping */
	nami_fdt_node_t u = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "test,uart");
	assert(u >= 0);
	assert(strcmp(nami_fdt_node_name(u), "uart@9000") == 0);
	assert(nami_fdt_find_alias("serial0") == u);

	/* Ranges translation */
	uint64_t pa = 0, sz = 0;
	assert(nami_fdt_get_reg(u, 0, &pa, &sz));
	assert(pa == 0x01009000ULL && sz == 0x1000ULL);
	assert(nami_fdt_get_reg_by_name(u, "aux", &pa, &sz));
	assert(pa == 0x0100a000ULL && sz == 0x200ULL);

	/* Generic ARM GIC SPI & PPI work in BOTH generic and Qualcomm modes */
	uint32_t intid = 0;
	assert(nami_fdt_get_irq_by_name(u, "uart_irq", &intid));
	assert(intid == 638U);
	assert(nami_fdt_get_irq_by_name(u, "ppi_irq", &intid));
	assert(intid == 30U);

	/* Generic board keys (arm,armv7-timer-mem + simple-framebuffer) work in BOTH modes */
	assert(nami_fdt_resolve_pa(NAMI_PA_BC_TIMER_CTL, &pa) && pa == 0x17c20000ULL);
	assert(nami_fdt_resolve_irq(NAMI_IRQ_BC_TIMER, &intid) && intid == 40U);
	assert(nami_fdt_resolve_pa(NAMI_PA_SPLASH_FB, &pa) && pa == 0x9c000000ULL);

	/* Generic DT regulator works in BOTH modes */
	char rname[32];
	uint32_t rmin = 0, rmax = 0;
	assert(nami_fdt_get_regulator(u, "generic-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "vdd_3v3") == 0 && rmin == 3300000U && rmax == 3300000U);
	assert(nami_fdt_find_regulator("vdd_3v3", &rmin, &rmax) && rmin == 3300000U && rmax == 3300000U);

#ifdef NAMI_FDT_TEST_GENERIC
	/* Generic mode: NO vendor resolver registered */
	assert(!nami_fdt_get_irq_by_name(u, "pdc_wake", &intid));
	assert(!nami_fdt_resolve_pa(NAMI_PA_IPCC, &pa));
	/* Qualcomm RPMh regulator names are not resolved, but bounds on leaf nodes still work gracefully */
	assert(nami_fdt_get_regulator(u, "vdd-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "regulator-pm8150-l5") == 0 && rmin == 720000U && rmax == 1056000U);
	assert(!nami_fdt_get_regulator(u, "arc-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(!nami_fdt_get_regulator(u, "init-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(!nami_fdt_find_regulator("ldoa5", &rmin, &rmax));
	assert(!nami_fdt_find_regulator("smpa4", &rmin, &rmax));
#else
	/* Qualcomm mode: PDC + RPMh regulators + Qualcomm board keys all resolve */
	assert(nami_fdt_get_irq_by_name(u, "pdc_wake", &intid));
	assert(intid == 513U);
	assert(nami_fdt_resolve_pa(NAMI_PA_IPCC, &pa) && pa == 0x01408000ULL);
	assert(nami_fdt_get_regulator(u, "vdd-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "ldoa5") == 0 && rmin == 720000U && rmax == 1056000U);
	assert(nami_fdt_get_regulator(u, "vdd2-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "smpa4") == 0 && rmin == 1800000U && rmax == 1800000U);
	assert(nami_fdt_get_regulator(u, "arc-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "cx.lvl") == 0 && rmin == 0U && rmax == 0U);
	assert(nami_fdt_get_regulator(u, "init-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "ldoc3") == 0 && rmin == 1200000U && rmax == 1200000U);
	assert(nami_fdt_find_regulator("ldoa5", &rmin, &rmax) && rmin == 720000U && rmax == 1056000U);
	assert(nami_fdt_find_regulator("smpa4", &rmin, &rmax) && rmin == 1800000U && rmax == 1800000U);
	assert(nami_fdt_find_regulator("ldoc3", &rmin, &rmax) && rmin == 1200000U && rmax == 1200000U);
	assert(!nami_fdt_find_regulator("cx.lvl", &rmin, &rmax)); /* ARC node has no bounds */
	assert(!nami_fdt_find_regulator("ldoz99", &rmin, &rmax));
#endif
	assert(!nami_fdt_get_regulator(u, "missing-supply", rname, sizeof(rname), &rmin, &rmax));

	/* GPIOs */
	nami_fdt_node_t gctrl = NAMI_FDT_NODE_INVALID;
	uint32_t pin = 0, flags = 0;
	assert(nami_fdt_get_gpio(u, "reset-gpios", 0, &gctrl, &pin, &flags));
	assert(gctrl == nami_fdt_find_phandle(3U) && pin == 42U && flags == 1U);
	assert(nami_fdt_get_gpio(u, "reset-gpios", 1, &gctrl, &pin, &flags));
	assert(pin == 99U && flags == 0U);
	assert(!nami_fdt_get_gpio(u, "reset-gpios", 2, &gctrl, &pin, &flags));

	/* SYS-62: a search continued from a match goes on under the other parents */
	nami_fdt_node_t m0 = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "test,multi");
	assert(m0 >= 0 && strcmp(nami_fdt_node_name(m0), "multi@0") == 0);
	nami_fdt_node_t m1 = nami_fdt_find_compatible(m0, "test,multi");
	assert(m1 >= 0 && strcmp(nami_fdt_node_name(m1), "multi@1") == 0);
	assert(nami_fdt_find_compatible(m1, "test,multi") == NAMI_FDT_NODE_INVALID);
	assert(nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "multi@") == m0);
	assert(nami_fdt_find_by_name_prefix(m0, "multi@") == m1);
	assert(nami_fdt_find_by_name_prefix(m1, "multi@") == NAMI_FDT_NODE_INVALID);

	/* Child bus slave addr */
	nami_fdt_node_t codec = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "cirrus,cs35l41");
	assert(codec >= 0);
	uint64_t slave_addr = 0;
	assert(nami_fdt_get_child_addr(codec, 0, &slave_addr));
	assert(slave_addr == 0x40ULL);
	/* Parent reg translates through /soc ranges */
	assert(nami_fdt_get_reg(nami_fdt_parent(codec), 0, &pa, &sz));
	assert(pa == 0x0100b000ULL && sz == 0x4000ULL);

	/* OPPs */
	struct nami_fdt_opp opps[4];
	uint32_t nopps = nami_fdt_get_opps(u, opps, 4);
	assert(nopps == 2U);
	assert(opps[0].hz == 300000000ULL && opps[0].microvolt == 650000U && opps[0].level == 64U);
	assert(opps[1].hz == 1804800000ULL && opps[1].microvolt == 920000U && opps[1].level == 256U);

	/* Negative / malformed FDT tests */
	assert(!nami_fdt_init_blob(NULL, 0));
	assert(!nami_fdt_init_blob(dtb, 16));
	assert(!nami_fdt_init_blob(dtb, dtb_len - 1)); /* truncated */
	uint8_t bad_magic[64];
	memset(bad_magic, 0, sizeof(bad_magic));
	assert(!nami_fdt_init_blob(bad_magic, sizeof(bad_magic)));

	/* Corrupt totalsize > NAMI_FDT_MAX_SIZE */
	uint8_t *copy = (uint8_t *)malloc(dtb_len);
	memcpy(copy, dtb, dtb_len);
	copy[4] = 0x01; /* 16 MiB > 2 MiB */
	assert(!nami_fdt_init_blob(copy, dtb_len));
	free(copy);

	/* Corrupt token inside struct block */
	copy = (uint8_t *)malloc(dtb_len);
	memcpy(copy, dtb, dtb_len);
	copy[56] = 0x7f; /* garbage token */
	assert(!nami_fdt_init_blob(copy, dtb_len));
	free(copy);

	free(dtb);
	nami_fdt_reset();
#ifdef NAMI_FDT_TEST_GENERIC
	printf("self-test (generic): ok (primitives, ranges, GIC SPI/PPI, generic regulators, simple-fb, malformed)\n");
#else
	printf("self-test (qcom): ok (primitives, ranges, PDC, GIC SPI/PPI, qcom+generic regulators, gpios, opp-v2, malformed)\n");
#endif
}

static int
dump_dtb(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open %s\n", path);
		return 2;
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0 || sz > (long)NAMI_FDT_MAX_SIZE) {
		fprintf(stderr, "invalid size %ld\n", sz);
		fclose(f);
		return 2;
	}
	uint8_t *buf = (uint8_t *)malloc((size_t)sz);
	assert(buf != NULL);
	if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		fprintf(stderr, "short read\n");
		free(buf);
		fclose(f);
		return 2;
	}
	fclose(f);

	if (!nami_fdt_init_blob(buf, (size_t)sz)) {
		fprintf(stderr, "nami_fdt_init_blob failed on %s\n", path);
		free(buf);
		return 1;
	}

	printf("META size=%u\n", nami_fdt_size());
	printf("META model=%s\n", nami_fdt_model());
	printf("META compatible=%s\n", nami_fdt_compatible());

	for (unsigned i = 0; i < NAMI_PA_COUNT; i++) {
		uint64_t pa = 0;
		if (nami_fdt_resolve_pa((nami_pa_id_t)i, &pa)) {
			printf("PA %s=0x%" PRIx64 "\n", kPaNames[i], pa);
		} else {
			printf("PA_MISS %s\n", kPaNames[i]);
		}
	}
	for (unsigned i = 0; i < NAMI_IRQ_COUNT; i++) {
		uint32_t intid = 0;
		if (nami_fdt_resolve_irq((nami_irq_id_t)i, &intid)) {
			printf("IRQ %s=%u\n", kIrqNames[i], intid);
		} else {
			printf("IRQ_MISS %s\n", kIrqNames[i]);
		}
	}
	for (unsigned i = 0; i < NAMI_STREAM_COUNT; i++) {
		uint32_t sid = 0, mask = 0;
		if (nami_fdt_resolve_stream((nami_stream_id_t)i, &sid, &mask)) {
			printf("STREAM %s=0x%x/0x%x\n", kStreamNames[i], sid, mask);
		} else {
			printf("STREAM_MISS %s\n", kStreamNames[i]);
		}
	}

	free(buf);
	return 0;
}

int
main(int argc, char **argv)
{
#ifndef NAMI_FDT_TEST_GENERIC
	/* Verify idempotent double registration as well. */
	nami_qcom_fdt_register();
	nami_qcom_fdt_register();
#endif
	if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
		test_primitives();
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "--dump") == 0) {
		return dump_dtb(argv[2]);
	}
	fprintf(stderr, "usage: %s --self-test | --dump <file.dtb>\n", argv[0]);
	return 2;
}

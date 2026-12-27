/*
 * test_nami_fdt.c — Standalone host unit test harness for xnu/src/bsd/dev/nami/core/nami_fdt.{c,h}.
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

	/* Enabled UART using interrupts-extended (PDC pin 1 -> SPI 481 -> INTID 513, plus GIC SPI 606 -> 638) */
	fb_begin(&fb, "uart@9000");
	fb_nop(&fb);
	fb_prop_str(&fb, "compatible", "test,uart");
	fb_prop_str(&fb, "status", "okay");
	uint32_t reg_ok[] = { 0x9000, 0x1000, 0xa000, 0x200 };
	fb_prop_u32s(&fb, "reg", reg_ok, 4);
	const char rnames[] = "main\0aux";
	fb_prop_bytes(&fb, "reg-names", rnames, sizeof(rnames));
	uint32_t irq_ext[] = { 2, 1, 4, 1, 0, 606, 4 };
	fb_prop_u32s(&fb, "interrupts-extended", irq_ext, 7);
	const char inames[] = "pdc_wake\0uart_irq";
	fb_prop_bytes(&fb, "interrupt-names", inames, sizeof(inames));
	uint32_t gpios[] = { 3, 42, 1, 3, 99, 0 };
	fb_prop_u32s(&fb, "reset-gpios", gpios, 6);
	uint32_t opp_ph[] = { 10 };
	fb_prop_u32s(&fb, "operating-points-v2", opp_ph, 1);
	uint32_t vdd_ph[] = { 20 }, vdd2_ph[] = { 21 };
	fb_prop_u32s(&fb, "vdd-supply", vdd_ph, 1);
	fb_prop_u32s(&fb, "vdd2-supply", vdd2_ph, 1);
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

	fb_end(&fb); /* /soc */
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

	/* interrupts-extended: PDC pin 1 -> 513, GIC SPI 606 -> 638 */
	uint32_t intid = 0;
	assert(nami_fdt_get_irq_by_name(u, "pdc_wake", &intid));
	assert(intid == 513U);
	assert(nami_fdt_get_irq_by_name(u, "uart_irq", &intid));
	assert(intid == 638U);

	/* GPIOs */
	nami_fdt_node_t gctrl = NAMI_FDT_NODE_INVALID;
	uint32_t pin = 0, flags = 0;
	assert(nami_fdt_get_gpio(u, "reset-gpios", 0, &gctrl, &pin, &flags));
	assert(gctrl == nami_fdt_find_phandle(3U) && pin == 42U && flags == 1U);
	assert(nami_fdt_get_gpio(u, "reset-gpios", 1, &gctrl, &pin, &flags));
	assert(pin == 99U && flags == 0U);
	assert(!nami_fdt_get_gpio(u, "reset-gpios", 2, &gctrl, &pin, &flags));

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

	/* Regulators (downstream qcom,resource-name + upstream qcom,pmic-id) */
	char rname[32];
	uint32_t rmin = 0, rmax = 0;
	assert(nami_fdt_get_regulator(u, "vdd-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "ldoa5") == 0 && rmin == 720000U && rmax == 1056000U);
	assert(nami_fdt_get_regulator(u, "vdd2-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(strcmp(rname, "smpa4") == 0 && rmin == 1800000U && rmax == 1800000U);
	assert(!nami_fdt_get_regulator(u, "missing-supply", rname, sizeof(rname), &rmin, &rmax));
	assert(nami_fdt_find_regulator("ldoa5", &rmin, &rmax) && rmin == 720000U && rmax == 1056000U);
	assert(nami_fdt_find_regulator("smpa4", &rmin, &rmax) && rmin == 1800000U && rmax == 1800000U);
	assert(!nami_fdt_find_regulator("ldoz99", &rmin, &rmax));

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
	printf("self-test: ok (primitives, ranges, PDC, interrupts-extended, gpios, child-reg, opp-v2, malformed)\n");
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

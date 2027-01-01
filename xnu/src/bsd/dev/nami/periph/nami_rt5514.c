/*
 * nami_rt5514.c — Realtek ALC5513 / RT5514 DMIC codec peripheral driver (SYS-15).
 *
 * Extracted from qcom/sweet_mic.c so Q6 AFE TX microphone capture stays generic
 * across Qualcomm phones. Binds over shared nami_geni I2C (NAMI_PA_MIC_SE),
 * nami_tlmm reset GPIO, and PMIC LDO GPIO; registers struct nami_mic_codec_ops
 * with core/sweet_audio.c only when the board selects "rt5514" or live FDT
 * declares an enabled "realtek,rt5514" node.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/systm.h>
#include "nami_audio.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#define RT_SAY(...)             printf("NAMI RT5514: " __VA_ARGS__)

/* Logical register window (RT5514_DSP_MAPPING) */
#define RT_MAP                  0x18000000u
#define RT_I2S_CTRL1            0x2010u
#define RT_DIG_SOURCE_CTRL      0x20a4u
#define RT_PLL_SOURCE_CTRL      0x2100u
#define RT_CLK_CTRL1            0x2104u
#define RT_CLK_CTRL2            0x2108u
#define RT_DOWNFILTER0_CTRL1    0x2190u
#define RT_DOWNFILTER0_CTRL2    0x2194u
#define RT_DOWNFILTER1_CTRL1    0x21a0u
#define RT_DOWNFILTER1_CTRL2    0x21a4u
#define RT_PWR_ANA2             0x2008u
#define RT_ANA_CTRL_PLL2_1      0x2250u
#define RT_ANA_CTRL_PLL2_2      0x2254u
#define RT_ANA_CTRL_PLL1_1      0x2260u
#define RT_ANA_CTRL_PLL1_2      0x2264u
#define RT_VENDOR_ID1           0x2ff0u
#define RT_VENDOR_ID2           0x2ff4u
#define RT_DEVICE_ID            0x10ec5514u
#define RT_AD_AD_MUTE           (1u << 7)

static nami_i2c_bus_t *rt_bus;
static uint64_t rt_se_pa;
static bool rt_found, rt_is_p;
static uint8_t rt_i2c_addr;
static uint32_t rt_reset_pin;
static uint32_t rt_reset_phandle;
static uint64_t rt_reset_ctrl_pa;
static bool rt_has_reset_pin;
static uint32_t rt_ldo_sid, rt_ldo_periph;

static void
rt_sleep_ms(uint32_t ms)
{
	nami_kpi_sleep_ms(ms);
}

static bool
rt_bus_init(void)
{
	if (!rt_bus) {
		uint64_t se_pa = rt_se_pa;
		if (se_pa == 0) {
			(void)nami_soc_pa(NAMI_PA_MIC_SE, &se_pa);
		}
		if (se_pa != 0) {
			rt_bus = nami_i2c_open_by_fdt_pa(se_pa, 100u, NAMI_I2C_OPEN_LATCH_FAIL);
		}
	}
	return nami_i2c_ready(rt_bus);
}

static int
rt_raw_read(uint32_t reg, uint32_t *val)
{
	uint8_t tx[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg };
	uint8_t rx[4] = { 0 };
	int err = nami_i2c_write_read(rt_bus, rt_i2c_addr, tx, 4, rx, 4);

	if (!err) {
		*val = ((uint32_t)rx[0] << 24) | ((uint32_t)rx[1] << 16) | ((uint32_t)rx[2] << 8) | rx[3];
	}
	return err;
}

static int
rt_raw_write(uint32_t reg, uint32_t val)
{
	uint8_t tx[8] = {
		(uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
		(uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val,
	};
	int err = nami_i2c_write_read(rt_bus, rt_i2c_addr, tx, 8, NULL, 0);

	if (err) {
		RT_SAY("codec write %#x <- %#x FAILED (%d)\n", reg, val, err);
	}
	return err;
}

static int
rt_bits(uint32_t reg, uint32_t mask, uint32_t val)
{
	uint32_t old = 0;
	int err = rt_raw_read(RT_MAP | reg, &old);

	return err ? err : rt_raw_write(RT_MAP | reg, (old & ~mask) | (val & mask));
}

static const uint32_t rt5514p_i2c_patch[][2] = {
	{ 0xfafafafa, 0x00000001 }, { 0x18002000, 0x000010ec }, { 0x18002004, 0x00808f81 }, { 0x18002008, 0x00770000 },
	{ 0x18002f08, 0x00000006 }, { 0x18002f10, 0x00000000 }, { 0x18002f10, 0x00000001 }, { 0xfafafafa, 0x00000000 },
	{ 0x18001104, 0x00000007 }, { 0x18001108, 0x00000000 }, { 0x1800110c, 0x00000000 }, { 0x18001100, 0x0000031f },
	{ 0x18002000, 0x000010ec },
};

static const uint32_t rt5514_i2c_patch[][2] = {
	{ 0x1800101c, 0x00000000 }, { 0x18001100, 0x0000031f }, { 0x18001104, 0x00000007 }, { 0x18001108, 0x00000000 },
	{ 0x1800110c, 0x00000000 }, { 0x18001110, 0x00000000 }, { 0x18001114, 0x00000001 }, { 0x18001118, 0x00000000 },
	{ 0x18002f08, 0x00000006 }, { 0x18002f00, 0x00055149 }, { 0x18002f00, 0x0005514b }, { 0x18002f00, 0x00055149 },
	{ 0xfafafafa, 0x00000001 }, { 0x18002f10, 0x00000001 }, { 0x18002f10, 0x00000000 }, { 0x18002f10, 0x00000001 },
	{ 0xfafafafa, 0x00000001 }, { 0x18002000, 0x000010ec }, { 0xfafafafa, 0x00000000 }, { 0x18001044, 0x00000000 },
};

static const uint32_t rt5514_regs_patch[][2] = {
	{ 0x2070, 0x00000040 }, { 0x2104, 0x380200c1 }, { 0x20ac, 0x44000eee }, { 0x2200, 0x00028704 }, { 0x2224, 0x00000800 },
	{ 0x2180, 0x00000003 }, { 0x2190, 0x0002042f }, { 0x2194, 0x0002042f }, { 0x2198, 0x10000342 }, { 0x21a0, 0x0002042f },
	{ 0x21a4, 0x0002042f }, { 0x21a8, 0x10000342 },
};

static void
rt_fdt_gpio_ctrl_meta(nami_fdt_node_t ctrl, uint32_t *out_phandle, uint64_t *out_pa)
{
	uint32_t ph = 0;
	uint64_t pa = 0;
	if (ctrl != NAMI_FDT_NODE_INVALID) {
		if (!nami_fdt_get_u32(ctrl, "phandle", &ph)) {
			(void)nami_fdt_get_u32(ctrl, "linux,phandle", &ph);
		}
		(void)nami_fdt_get_reg(ctrl, 0, &pa, NULL);
	}
	if (out_phandle != NULL) {
		*out_phandle = ph;
	}
	if (out_pa != NULL) {
		*out_pa = pa;
	}
}

static nami_gpio_ctrl_t *
rt_resolve_gpio_ctrl(uint32_t phandle, uint64_t ctrl_pa)
{
	nami_gpio_ctrl_t *ctrl = NULL;
	if (phandle != 0) {
		ctrl = nami_gpio_find_by_phandle(phandle);
	}
	if (ctrl == NULL && ctrl_pa != 0) {
		ctrl = nami_gpio_find_by_pa(ctrl_pa);
	}
	if (ctrl == NULL) {
		ctrl = nami_gpio_default();
	}
	return ctrl;
}

static bool
rt_reset_gpio(bool high)
{
	if (!rt_has_reset_pin) {
		return true;
	}
	nami_gpio_ctrl_t *gctrl = rt_resolve_gpio_ctrl(rt_reset_phandle, rt_reset_ctrl_pa);
	return nami_gpio_ctrl_config(gctrl, rt_reset_pin,
	    NAMI_GPIO_DIR_OUT | (high ? NAMI_GPIO_OUT_HIGH : NAMI_GPIO_OUT_LOW),
	    NAMI_GPIO_PULL_NONE, 2u, 0u) == 0;
}

static bool
rt5514_init(uint32_t initial_gain)
{
	uint32_t id2 = 0, id1 = 0;
	int err;

	if (rt_found) {
		return true;
	}
	if (rt_i2c_addr == 0 || !rt_bus_init()) {
		return false;
	}
	if (rt_ldo_periph != 0) {
		(void)nami_amp_pmic_gpio(rt_ldo_sid, rt_ldo_periph, 1);
	}
	if (rt_has_reset_pin) {
		RT_SAY("codec reset: TLMM %u low, then high\n", rt_reset_pin);
		if (!rt_reset_gpio(false)) {
			return false;
		}
		rt_sleep_ms(10);
		(void)rt_reset_gpio(true);
		rt_sleep_ms(20);
	}
	err = rt_raw_read(RT_MAP | RT_VENDOR_ID2, &id2);
	if (err || id2 != RT_DEVICE_ID) {
		err = rt_raw_read(RT_MAP | RT_VENDOR_ID2, &id2);
	}
	(void)rt_raw_read(RT_MAP | RT_VENDOR_ID1, &id1);
	RT_SAY("codec at %#x: VENDOR_ID2 %#x VENDOR_ID1 %#x (err %d, SE irq %#x)\n",
	    rt_i2c_addr, id2, id1, err, nami_i2c_last_status(rt_bus));
	if (err || id2 != RT_DEVICE_ID) {
		RT_SAY("no ALC5513/RT5514 answered at %#x\n", rt_i2c_addr);
		return false;
	}
	rt_is_p = (id1 == 0x80u);
	if (rt_is_p) {
		for (unsigned i = 0; i < sizeof(rt5514p_i2c_patch) / sizeof(rt5514p_i2c_patch[0]) && !err; i++) {
			err = rt_raw_write(rt5514p_i2c_patch[i][0], rt5514p_i2c_patch[i][1]);
		}
	} else {
		for (unsigned i = 0; i < sizeof(rt5514_i2c_patch) / sizeof(rt5514_i2c_patch[0]) && !err; i++) {
			err = rt_raw_write(rt5514_i2c_patch[i][0], rt5514_i2c_patch[i][1]);
		}
	}
	for (unsigned i = 0; i < sizeof(rt5514_regs_patch) / sizeof(rt5514_regs_patch[0]) && !err; i++) {
		err = rt_raw_write(RT_MAP | rt5514_regs_patch[i][0], rt5514_regs_patch[i][1]);
	}
	/* DAI: DSP_A NB/NF; TDM 8 slots x 32 bits both ways; 16-bit words */
	err = err || rt_bits(RT_I2S_CTRL1, (7u << 16) | (1u << 25) | (1u << 26), 2u << 16) ||
	    rt_bits(RT_I2S_CTRL1, (1u << 28) | (3u << 10) | (3u << 6) | (3u << 8) | (3u << 4) | (1u << 30),
	        (1u << 28) | (3u << 10) | (3u << 6) | (3u << 8) | (3u << 4)) ||
	    rt_bits(RT_I2S_CTRL1, 3u, 0);
	/* PLL from BCLK 12.288 -> 12.288 MHz: K 4, N 4, M bypassed; sysclk from PLL; pre-divider 0 */
	if (rt_is_p) {
		err = err || rt_bits(RT_PLL_SOURCE_CTRL, 7u << 8, 3u << 8) ||
		    rt_raw_write(RT_MAP | RT_ANA_CTRL_PLL2_1, (4u << 16) | (4u << 4)) ||
		    rt_bits(RT_ANA_CTRL_PLL2_2, 1u << 2, 1u << 2);
	} else {
		err = err || rt_bits(RT_PLL_SOURCE_CTRL, 7u << 12, 3u << 12) ||
		    rt_raw_write(RT_MAP | RT_ANA_CTRL_PLL1_1, (4u << 16) | (4u << 4)) ||
		    rt_bits(RT_ANA_CTRL_PLL1_2, 1u << 2, 1u << 2);
	}
	err = err || rt_bits(RT_CLK_CTRL2, 3u, 3u) || rt_bits(RT_CLK_CTRL1, 0xfu, 1u) ||
	    rt_bits(RT_CLK_CTRL2, (7u << 8) | (7u << 4), 0);
	/* Stereo1 DMIC Mux = DMIC1; ADC1 capture volume; muted until path runs */
	err = err || rt_bits(RT_DIG_SOURCE_CTRL, 1u, 0) ||
	    rt_bits(RT_DOWNFILTER0_CTRL1, (0x3fu << 1) | RT_AD_AD_MUTE, (initial_gain << 1) | RT_AD_AD_MUTE) ||
	    rt_bits(RT_DOWNFILTER0_CTRL2, (0x3fu << 1) | RT_AD_AD_MUTE, (initial_gain << 1) | RT_AD_AD_MUTE);
	RT_SAY("codec (%s) %s: DSP_A TDM 8x32, 16-bit, PLL%u, DMIC1 -> Stereo1, ADC1 gain %u\n",
	    rt_is_p ? "rt5514p" : "rt5514", err ? "CONFIGURATION FAILED" : "configured",
	    rt_is_p ? 2u : 1u, initial_gain);
	rt_found = !err;
	return rt_found;
}

static bool
rt5514_power_on(void)
{
	int err;

	if (rt_is_p) {
		err = rt_bits(RT_ANA_CTRL_PLL2_2, 1u, 1u) || rt_bits(RT_PWR_ANA2, 1u << 20, 1u << 20) ||
		    rt_bits(RT_PWR_ANA2, 1u << 22, 1u << 22);
	} else {
		err = rt_bits(RT_ANA_CTRL_PLL1_2, 1u, 1u) || rt_bits(RT_PWR_ANA2, 1u << 16, 1u << 16) ||
		    rt_bits(RT_PWR_ANA2, 1u << 18, 1u << 18);
	}
	/* ADC stereo1 filter; DMIC clock 12.288 MHz / 8 = 1.536 MHz */
	err = err || rt_bits(RT_CLK_CTRL1, 1u << 23, 1u << 23) || rt_bits(RT_CLK_CTRL1, 7u << 8, 3u << 8);
	/* Mute all four ADC paths, then unmute Stereo1 after 85 ms settle */
	err = err || rt_bits(RT_DOWNFILTER0_CTRL1, RT_AD_AD_MUTE, RT_AD_AD_MUTE) ||
	    rt_bits(RT_DOWNFILTER0_CTRL2, RT_AD_AD_MUTE, RT_AD_AD_MUTE) ||
	    rt_bits(RT_DOWNFILTER1_CTRL1, RT_AD_AD_MUTE, RT_AD_AD_MUTE) ||
	    rt_bits(RT_DOWNFILTER1_CTRL2, RT_AD_AD_MUTE, RT_AD_AD_MUTE);
	rt_sleep_ms(85);
	err = err || rt_bits(RT_DOWNFILTER0_CTRL1, RT_AD_AD_MUTE, 0) ||
	    rt_bits(RT_DOWNFILTER0_CTRL2, RT_AD_AD_MUTE, 0);
	RT_SAY("codec %s\n", err ? "POWER-UP FAILED" : "powered: PLL, ADC filter 1, DMIC 1.536 MHz, unmuted");
	return !err;
}

static void
rt5514_power_off(void)
{
	if (!rt_found) {
		return;
	}
	(void)rt_bits(RT_DOWNFILTER0_CTRL1, RT_AD_AD_MUTE, RT_AD_AD_MUTE);
	(void)rt_bits(RT_DOWNFILTER0_CTRL2, RT_AD_AD_MUTE, RT_AD_AD_MUTE);
	(void)rt_bits(RT_CLK_CTRL1, 1u << 23, 0);
	if (rt_is_p) {
		(void)rt_bits(RT_PWR_ANA2, (1u << 22) | (1u << 20), 0);
		(void)rt_bits(RT_ANA_CTRL_PLL2_2, 1u, 0);
	} else {
		(void)rt_bits(RT_PWR_ANA2, (1u << 18) | (1u << 16), 0);
		(void)rt_bits(RT_ANA_CTRL_PLL1_2, 1u, 0);
	}
	RT_SAY("codec powered down\n");
}

static bool
rt5514_set_gain(uint32_t gain)
{
	if (!rt_found) {
		return false;
	}
	gain = gain > 63u ? 63u : gain;
	return rt_bits(RT_DOWNFILTER0_CTRL1, 0x3fu << 1, gain << 1) == 0 &&
	    rt_bits(RT_DOWNFILTER0_CTRL2, 0x3fu << 1, gain << 1) == 0;
}

static const char *
rt5514_variant(void)
{
	return rt_found ? (rt_is_p ? "rt5514p" : "rt5514") : "not found";
}

static const struct nami_mic_codec_ops nami_rt5514_ops = {
	NAMI_OPS_INIT(NAMI_MIC_CODEC_OPS_ABI_VERSION, struct nami_mic_codec_ops),
	.name      = "rt5514",
	.init      = rt5514_init,
	.power_on  = rt5514_power_on,
	.power_off = rt5514_power_off,
	.set_gain  = rt5514_set_gain,
	.variant   = rt5514_variant,
};

/*
 * The chip's I2C node. A board may list the chip twice, on I2C (control) and on SPI (its DSP), both "realtek,rt5514"
 * (SYS-63: Pixel 5). An SPI device has the required "spi-max-frequency" and a chip select where I2C has its address.
 */
static nami_fdt_node_t
rt_fdt_find_i2c(uint64_t *se_pa, uint8_t *i2c_addr)
{
	int depth = 0;

	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	    n != NAMI_FDT_NODE_INVALID; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_is_compatible(n, "realtek,rt5514")) {
			continue;
		}
		nami_fdt_node_t parent = nami_fdt_parent(n);
		uint64_t pa = 0, addr = 0;
		if (parent == NAMI_FDT_NODE_INVALID || !nami_fdt_node_enabled(parent) ||
		    nami_fdt_get_prop(n, "spi-max-frequency", NULL) != NULL ||
		    !nami_fdt_get_child_addr(n, 0u, &addr) || addr == 0 || addr > 0x7fu ||
		    !nami_fdt_get_reg(parent, 0, &pa, NULL) || pa == 0) {
			continue;
		}
		*se_pa = pa;
		*i2c_addr = (uint8_t)addr;
		return n;
	}
	return NAMI_FDT_NODE_INVALID;
}

static void
nami_rt5514_startup(void)
{
	char codec_name[32];
	bool board_wants = false;
	bool fdt_present = false;

	codec_name[0] = '\0';
	if (nami_board_prop_str("audio-mic-codec", codec_name, sizeof(codec_name)) &&
	    strcmp(codec_name, "rt5514") == 0) {
		board_wants = true;
		uint32_t v = 0, sid = 0, periph = 0;
		bool got_explicit = false;
		if (nami_board_prop_u32("audio-mic-codec-addr", &v)) {
			rt_i2c_addr = (uint8_t)v;
			got_explicit = true;
		}
		if (nami_board_prop_u32("audio-mic-codec-reset-pin", &v) && v != 0) {
			rt_reset_pin = v;
			rt_has_reset_pin = true;
			got_explicit = true;
		}
		if (nami_board_prop_u32_pair("audio-mic-codec-ldo", &sid, &periph)) {
			rt_ldo_sid = sid;
			rt_ldo_periph = periph;
			got_explicit = true;
		}
		if (!got_explicit) {
			/* Fallback for older ADTs that only carry packed audio-cfg. */
			struct nami_audio_cfg acfg;
			if (nami_board_audio_cfg(&acfg)) {
				rt_i2c_addr = (uint8_t)acfg.mic_codec_addr;
				if (acfg.mic_codec_reset_pin != 0) {
					rt_reset_pin = acfg.mic_codec_reset_pin;
					rt_has_reset_pin = true;
				}
				rt_ldo_sid = acfg.mic_codec_ldo_sid;
				rt_ldo_periph = acfg.mic_codec_ldo_periph;
			}
		}
	}
	if (nami_fdt_available()) {
		uint64_t se_pa = 0;
		uint8_t addr = 0;
		nami_fdt_node_t n = rt_fdt_find_i2c(&se_pa, &addr);
		if (n != NAMI_FDT_NODE_INVALID) {
			fdt_present = true;
			rt_se_pa = se_pa;
			rt_i2c_addr = addr;
			nami_fdt_node_t rst_ctrl = NAMI_FDT_NODE_INVALID;
			uint32_t pin = 0, flags = 0;
			if (nami_fdt_get_gpio(n, "reset-gpio", 0u, &rst_ctrl, &pin, &flags) ||
			    nami_fdt_get_gpio(n, "reset-gpios", 0u, &rst_ctrl, &pin, &flags)) {
				rt_reset_pin = pin;
				rt_fdt_gpio_ctrl_meta(rst_ctrl, &rt_reset_phandle, &rt_reset_ctrl_pa);
				rt_has_reset_pin = true;
			}
		}
	}
	if (!board_wants && !fdt_present) {
		RT_SAY("not configured on this board; skipping\n");
		nami_iface_decline("nami_mic_codec_ops", "chip-absent");
		return;
	}
	if (rt_i2c_addr == 0) {
		RT_SAY("missing I2C address; skipping\n");
		nami_iface_decline("nami_mic_codec_ops", "no-i2c-addr");
		return;
	}
	nami_audio_register_mic_codec(&nami_rt5514_ops);
	RT_SAY("registered mic codec (se=%#llx i2c=%#x reset_gpio=%s(%u) ldo=%u:%#x)\n",
	    (unsigned long long)rt_se_pa, rt_i2c_addr, rt_has_reset_pin ? "yes" : "none", rt_reset_pin, rt_ldo_sid, rt_ldo_periph);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "rt5514", nami_rt5514_startup);
#endif /* ARM64_BOARD_CONFIG_NAMI */

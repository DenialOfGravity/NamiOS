/*
 * nami_geni.c — Shared Qualcomm QUPv3 GENI bus driver (I2C, SPI, UART helpers) (SYS-14).
 *
 * Consolidates the duplicated GENI FIFO/IRQ/abort engines, GCC vote/RCG setup,
 * and per-SE mutex locking across SE0 (SPI touch), SE5 (UART BT), SE7 (I2C mic/NFC),
 * and SE9 (I2C haptic/amps/camera PMIC).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_bus.h"
#include "nami_startup.h"
#include "nami_tlmm.h"
#include "nami_geni.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define GENI_MAX_BUSES   8u
#define GENI_MAX_FILTERS 4u
#define GENI_PACK0_BYTE  0x0007f8feu
#define GENI_PACK1_BYTE  0x000ffefeu

#define GENI_I2C_NACK    (1u << 10)
#define GENI_I2C_ERRORS  (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (3u << 24) | (3u << 28))
#define GENI_I2C_EVENTS  (NAMI_GENI_CMD_DONE | GENI_I2C_ERRORS | NAMI_GENI_RX_WM_IRQ | \
                          NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ)

#define GENI_SPI_ERRORS  (0x3eu | (3u << 28))
#define GENI_SPI_EVENTS  (NAMI_GENI_CMD_DONE | GENI_SPI_ERRORS | NAMI_GENI_RX_WM_IRQ | \
                          NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ)
#define GENI_SPI_TX_ONLY   1u
#define GENI_SPI_RX_ONLY   2u
#define GENI_SPI_TX_AND_RX 3u

struct geni_tx_filter {
	uint8_t                    addr;
	bool                       required;
	nami_geni_i2c_tx_filter_t  fn;
};

struct nami_geni_bus {
	uint64_t      se_pa;
	const char   *name;
	unsigned      proto;
	vm_offset_t   se;
	lck_mtx_t     mtx;
	bool          mtx_inited;
	bool          ready;
	bool          dead;
	uint32_t      khz;
	uint32_t      tx_depth;
	uint32_t      rx_depth;
	uint32_t      fifo_words;
	uint32_t      irq_last;
	struct geni_tx_filter filters[GENI_MAX_FILTERS];
	unsigned      nfilters;
};

static LCK_GRP_DECLARE(geni_grp, "nami_geni");
static LCK_MTX_DECLARE(geni_pool_mtx, &geni_grp);
static struct nami_geni_bus geni_buses[GENI_MAX_BUSES];
static unsigned geni_bus_n;
static vm_offset_t geni_gcc_va;

static vm_offset_t
geni_gcc_map(void)
{
	vm_offset_t va = __atomic_load_n(&geni_gcc_va, __ATOMIC_ACQUIRE);
	if (va != 0) {
		return va;
	}
	uint64_t gcc_pa = 0;
	if (!nami_soc_pa(NAMI_PA_GCC, &gcc_pa)) {
		return 0;
	}
	va = ml_io_map((vm_offset_t)gcc_pa, 0x60000);
	if (va != 0) {
		__atomic_store_n(&geni_gcc_va, va, __ATOMIC_RELEASE);
	}
	return va;
}

static bool
geni_wait_clear(vm_offset_t base, uint32_t off, uint32_t mask, unsigned loops)
{
	for (unsigned i = 0; i < loops; ++i) {
		if (!(nami_geni_rd(base, off) & mask)) {
			return true;
		}
		delay(1);
	}
	return false;
}

bool
nami_geni_se_wait(vm_offset_t se_va, uint32_t off, uint32_t mask, bool set, unsigned us)
{
	for (unsigned i = 0; i <= us; i += 10) {
		if (!!(nami_geni_rd(se_va, off) & mask) == set) {
			return true;
		}
		delay(10);
	}
	return false;
}

bool
nami_geni_clocks_enable(const struct nami_geni_clk_desc *clk, const char *tag)
{
	if (!clk || (clk->vote_off == 0 && clk->rcg_off == 0 && clk->nbranches == 0)) {
		return true;
	}
	vm_offset_t gcc = geni_gcc_map();
	if (!gcc) {
		printf("NAMI GENI (%s): missing GCC mapping\n", tag ? tag : "?");
		return false;
	}
	if (clk->vote_off != 0 && clk->vote_bits != 0) {
		uint32_t cur = nami_geni_rd(gcc, clk->vote_off);
		if ((cur & clk->vote_bits) != clk->vote_bits) {
			nami_geni_wr(gcc, clk->vote_off, cur | clk->vote_bits);
		}
	}
	if (clk->rcg_off != 0) {
		uint32_t cfg = nami_geni_rd(gcc, clk->rcg_off + 4u);
		uint32_t dfs = nami_geni_rd(gcc, clk->rcg_off + 0x14u);
		if (dfs & 1u) {
			uint32_t dcfg = nami_geni_rd(gcc, clk->rcg_off + 0x1cu);
			if ((dcfg & 0x371fu) != 1u) {
				printf("NAMI GENI (%s): DFS level 0 %#x is not XO/1\n", tag ? tag : "?", dcfg);
				return false;
			}
		} else if ((cfg & 0x371fu) != 1u || (cfg & (1u << 20)) != 0) {
			/* Skip RCG update if already running at XO/1 (19.2 MHz). */
			cfg = (cfg & ~(0x371fu | (1u << 20))) | 1u;
			nami_geni_wr(gcc, clk->rcg_off + 4u, cfg);
			nami_geni_wr(gcc, clk->rcg_off, nami_geni_rd(gcc, clk->rcg_off) | 1u);
			if (!geni_wait_clear(gcc, clk->rcg_off, 1u, 5000)) {
				printf("NAMI GENI (%s): RCG update timeout\n", tag ? tag : "?");
				return false;
			}
		}
	}
	for (unsigned i = 0; i < clk->nbranches && i < NAMI_GENI_MAX_BRANCHES; ++i) {
		uint32_t br = clk->branches[i];
		uint32_t cbcr = nami_geni_rd(gcc, br);
		if (cbcr & 2u) {
			continue; /* hardware clock-gated branch reads CLK_OFF=1 while idle */
		}
		if (!geni_wait_clear(gcc, br, 1u << 31, 5000)) {
			printf("NAMI GENI (%s): GCC branch %#x halted (%#x)\n",
			    tag ? tag : "?", br, nami_geni_rd(gcc, br));
			return false;
		}
	}
	return true;
}

bool
nami_geni_se_probe(uint64_t se_pa, uint64_t wrap_pa, unsigned want_proto,
    const char *tag, struct nami_geni_se_info *out)
{
	if (!se_pa || !out) {
		return false;
	}
	vm_offset_t se = ml_io_map((vm_offset_t)se_pa, 0x4000);
	vm_offset_t wrap = wrap_pa ? ml_io_map((vm_offset_t)wrap_pa, 0x1000) : 0;
	if (!se || (wrap_pa && !wrap)) {
		printf("NAMI GENI (%s): MMIO mapping failed\n", tag ? tag : "?");
		return false;
	}
	uint32_t fw = nami_geni_rd(se, NAMI_GENI_FW_REVISION);
	uint32_t ifd = nami_geni_rd(se, NAMI_GENI_IF_DISABLE_RO);
	uint32_t p0 = nami_geni_rd(se, NAMI_GENI_HW_PARAM_0);
	uint32_t p1 = nami_geni_rd(se, NAMI_GENI_HW_PARAM_1);
	unsigned proto = (fw >> 8) & 0xffu;
	uint32_t tx_w = (p0 >> 24) & 0x3fu, rx_w = (p1 >> 24) & 0x3fu;
	uint32_t tx_d = (p0 >> 16) & 0x3fu, rx_d = (p1 >> 16) & 0x3fu;

	if (proto != want_proto || (ifd & 1u) || tx_w != 32u || rx_w != 32u || tx_d < 2u || rx_d < 2u) {
		printf("NAMI GENI (%s): bad FW/FIFO (fw=%#x proto=%u want=%u ifd=%#x tx=%ux%u rx=%ux%u)\n",
		    tag ? tag : "?", fw, proto, want_proto, ifd, tx_d, tx_w, rx_d, rx_w);
		return false;
	}
	out->se_va = se;
	out->wrap_va = wrap;
	out->fw_rev = fw;
	out->qup_ver = wrap ? nami_geni_rd(wrap, 0x4) : 0;
	out->tx_depth = tx_d;
	out->tx_width = tx_w;
	out->rx_depth = rx_d;
	out->rx_width = rx_w;
	return true;
}

void
nami_geni_se_fifo_common_init(vm_offset_t se)
{
	nami_geni_wr(se, NAMI_GENI_GSI_EVENT_EN, 0);
	nami_geni_wr(se, NAMI_GENI_SE_IRQ_EN, 0);
	nami_geni_wr(se, NAMI_GENI_S_IRQ_EN, 0);
	nami_geni_wr(se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_S_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_DMA_TX_IRQ_CLR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_DMA_RX_IRQ_CLR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_DMA_MODE_EN, 0);
	nami_geni_wr(se, NAMI_GENI_CGC_CTRL, nami_geni_rd(se, NAMI_GENI_CGC_CTRL) | 0x7fu);
	nami_geni_wr(se, NAMI_GENI_DMA_GEN_CFG, nami_geni_rd(se, NAMI_GENI_DMA_GEN_CFG) | 0x0fu);
	nami_geni_wr(se, NAMI_GENI_OUTPUT_CTRL, 0x7fu);
	nami_geni_wr(se, NAMI_GENI_FORCE_DEFAULT, 1u);
}

void
nami_geni_se_cancel_abort_m(vm_offset_t se)
{
	nami_geni_wr(se, NAMI_GENI_M_CMD_CTRL, 1u << 2);
	if (!nami_geni_se_wait(se, NAMI_GENI_M_IRQ_STATUS, NAMI_GENI_CMD_CANCEL, true, 2000)) {
		nami_geni_wr(se, NAMI_GENI_M_CMD_CTRL, 1u << 1);
		(void)nami_geni_se_wait(se, NAMI_GENI_M_IRQ_STATUS, NAMI_GENI_CMD_ABORT, true, 2000);
	}
	nami_geni_wr(se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
}

void
nami_geni_se_cancel_abort_s(vm_offset_t se)
{
	if (nami_geni_rd(se, NAMI_GENI_STATUS) & NAMI_GENI_S_ACTIVE) {
		nami_geni_wr(se, NAMI_GENI_S_CMD_CTRL, 1u << 2);
		if (!nami_geni_se_wait(se, NAMI_GENI_S_IRQ_STATUS, NAMI_GENI_CMD_CANCEL, true, 2000)) {
			nami_geni_wr(se, NAMI_GENI_S_CMD_CTRL, 1u << 1);
			(void)nami_geni_se_wait(se, NAMI_GENI_S_CMD_CTRL, 1u << 1, false, 2000);
			nami_geni_wr(se, NAMI_GENI_FORCE_DEFAULT, 1u);
		}
	}
	nami_geni_wr(se, NAMI_GENI_S_IRQ_CLEAR, 0xffffffffu);
}

static struct nami_geni_bus *
geni_bus_find_or_alloc(uint64_t se_pa, const char *name, unsigned proto)
{
	lck_mtx_lock(&geni_pool_mtx);
	for (unsigned i = 0; i < geni_bus_n; ++i) {
		if (geni_buses[i].se_pa == se_pa) {
			struct nami_geni_bus *b = &geni_buses[i];
			if (name && (!b->name || !strcmp(b->name, "geni") || !strcmp(b->name, "i2c"))) {
				b->name = name;
			}
			lck_mtx_unlock(&geni_pool_mtx);
			return b;
		}
	}
	if (geni_bus_n >= GENI_MAX_BUSES) {
		lck_mtx_unlock(&geni_pool_mtx);
		printf("NAMI GENI: bus pool full (%u)\n", GENI_MAX_BUSES);
		return NULL;
	}
	struct nami_geni_bus *b = &geni_buses[geni_bus_n++];
	bzero(b, sizeof(*b));
	b->se_pa = se_pa;
	b->name = name ? name : "geni";
	b->proto = proto;
	lck_mtx_init(&b->mtx, &geni_grp, LCK_ATTR_NULL);
	b->mtx_inited = true;
	lck_mtx_unlock(&geni_pool_mtx);
	return b;
}

static void
geni_i2c_apply_khz_locked(struct nami_geni_bus *b, uint32_t khz)
{
	/* Linux drivers/i2c/busses/i2c-qcom-geni.c timing table for 19.2 MHz SE clock */
	if (khz >= 400u) {
		nami_geni_wr(b->se, NAMI_GENI_M_CLK_CFG, (2u << 4) | 1u);
		nami_geni_wr(b->se, NAMI_GENI_I2C_SCL, (5u << 20) | (12u << 10) | 24u);
		b->khz = 400u;
	} else {
		nami_geni_wr(b->se, NAMI_GENI_M_CLK_CFG, (7u << 4) | 1u);
		nami_geni_wr(b->se, NAMI_GENI_I2C_SCL, (10u << 20) | (11u << 10) | 26u);
		b->khz = 100u;
	}
}

static void
geni_abort_locked(struct nami_geni_bus *b)
{
	nami_geni_wr(b->se, NAMI_GENI_M_CMD_CTRL, 2u);
	bool done = false;
	for (unsigned i = 0; i < 5000; ++i) {
		if (nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS) & NAMI_GENI_CMD_ABORT) {
			done = true;
			break;
		}
		delay(1);
	}
	for (unsigned i = 0; i < 64 && (nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu); ++i) {
		(void)nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
	}
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	if (!done || !geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		b->dead = true;
		printf("NAMI GENI (%s): abort failed status=%#x irq=%#x; stopping\n",
		    b->name, nami_geni_rd(b->se, NAMI_GENI_STATUS),
		    nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS));
	}
}

struct nami_geni_bus *
nami_geni_i2c_open(const struct nami_geni_i2c_cfg *cfg)
{
	if (!cfg || cfg->se_pa == 0) {
		return NULL;
	}
	struct nami_geni_bus *b = geni_bus_find_or_alloc(cfg->se_pa, cfg->name, NAMI_GENI_PROTO_I2C);
	if (!b) {
		return NULL;
	}
	lck_mtx_lock(&b->mtx);
	if (b->ready) {
		lck_mtx_unlock(&b->mtx);
		return b;
	}
	if (b->dead) {
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	if (!nami_geni_clocks_enable(&cfg->clk, b->name)) {
		if (cfg->latch_fail) {
			b->dead = true;
		}
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	if (cfg->pin_func != 0) {
		(void)nami_gpio_cfg(cfg->pin_sda, cfg->pin_func, NAMI_GPIO_PULL_NONE, NAMI_GPIO_DRV_2MA, false, false);
		(void)nami_gpio_cfg(cfg->pin_scl, cfg->pin_func, NAMI_GPIO_PULL_NONE, NAMI_GPIO_DRV_2MA, false, false);
	}
	struct nami_geni_se_info info;
	if (!nami_geni_se_probe(cfg->se_pa, 0, NAMI_GENI_PROTO_I2C, b->name, &info)) {
		if (cfg->latch_fail) {
			b->dead = true;
		}
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	b->se = info.se_va;
	b->tx_depth = info.tx_depth;
	b->rx_depth = info.rx_depth;
	if (nami_geni_rd(b->se, NAMI_GENI_STATUS) & 0x1001u) {
		printf("NAMI GENI (%s): SE busy (another EE?)\n", b->name);
		if (cfg->latch_fail) {
			b->dead = true;
		}
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	nami_geni_se_fifo_common_init(b->se);
	nami_geni_wr(b->se, NAMI_GENI_CLK_SEL, 0);
	geni_i2c_apply_khz_locked(b, cfg->khz ? cfg->khz : 100u);
	nami_geni_wr(b->se, NAMI_GENI_BYTE_GRAN, 0);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_RFR_WM, b->rx_depth - 1u);
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_EN, GENI_I2C_EVENTS);
	b->ready = nami_geni_rd(b->se, NAMI_GENI_TX_PACK0) == GENI_PACK0_BYTE &&
	    nami_geni_rd(b->se, NAMI_GENI_RX_PACK0) == GENI_PACK0_BYTE &&
	    !(nami_geni_rd(b->se, NAMI_GENI_TX_FIFO_STATUS) & 0xfffffffu) &&
	    !(nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu);
	if (!b->ready && cfg->latch_fail) {
		b->dead = true;
	}
	printf("NAMI GENI (%s): I2C %s (%u kHz, fw=%#x tx=%u rx=%u)\n",
	    b->name, b->ready ? "ready" : "FAILED", b->khz, info.fw_rev, b->tx_depth, b->rx_depth);
	bool ok = b->ready;
	lck_mtx_unlock(&b->mtx);
	return ok ? b : NULL;
}

static bool
geni_i2c_tx_check_locked(struct nami_geni_bus *b, uint8_t addr, const uint8_t *tx, unsigned nt)
{
	for (unsigned i = 0; i < b->nfilters; ++i) {
		if (b->filters[i].addr == addr) {
			if (!b->filters[i].fn) {
				return !b->filters[i].required;
			}
			return b->filters[i].fn(tx, nt);
		}
	}
	return true;
}

int
nami_geni_i2c_set_filter(struct nami_geni_bus *b, uint8_t addr, nami_geni_i2c_tx_filter_t fn)
{
	if (!b) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	for (unsigned i = 0; i < b->nfilters; ++i) {
		if (b->filters[i].addr == addr) {
			b->filters[i].fn = fn;
			b->filters[i].required = (fn != NULL);
			lck_mtx_unlock(&b->mtx);
			return 0;
		}
	}
	if (b->nfilters >= GENI_MAX_FILTERS) {
		lck_mtx_unlock(&b->mtx);
		return ENOSPC;
	}
	b->filters[b->nfilters].addr = addr;
	b->filters[b->nfilters].fn = fn;
	b->filters[b->nfilters].required = (fn != NULL);
	b->nfilters++;
	lck_mtx_unlock(&b->mtx);
	return 0;
}

int
nami_geni_i2c_require_filter_pa(uint64_t se_pa, uint8_t addr, nami_geni_i2c_tx_filter_t fn)
{
	if (se_pa == 0) {
		return ENODEV;
	}
	struct nami_geni_bus *b = geni_bus_find_or_alloc(se_pa, "i2c", NAMI_GENI_PROTO_I2C);
	if (!b) {
		return ENOMEM;
	}
	return nami_geni_i2c_set_filter(b, addr, fn);
}

int
nami_geni_i2c_require_filter(nami_pa_id_t se_id, uint8_t addr, nami_geni_i2c_tx_filter_t fn)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return ENODEV;
	}
	return nami_geni_i2c_require_filter_pa(se_pa, addr, fn);
}

int
nami_geni_i2c_set_khz(struct nami_geni_bus *b, uint32_t khz)
{
	if (!b || (khz != 100u && khz != 400u)) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	if (b->ready && !b->dead && b->se != 0 && geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		geni_i2c_apply_khz_locked(b, khz);
	} else {
		b->khz = khz;
	}
	lck_mtx_unlock(&b->mtx);
	return 0;
}

uint32_t
nami_geni_i2c_get_khz(struct nami_geni_bus *b)
{
	return b ? b->khz : 0;
}

uint32_t
nami_geni_bus_last_irq(struct nami_geni_bus *b)
{
	return b ? b->irq_last : 0;
}

bool
nami_geni_bus_ready(struct nami_geni_bus *b)
{
	return b && b->ready && !b->dead;
}

static int
geni_i2c_msg_locked(struct nami_geni_bus *b, uint8_t addr, const uint8_t *tx, unsigned nt,
    uint8_t *rx, unsigned nr, bool stretch)
{
	if (!b->ready || b->dead || nt > 64u || nr > 64u || (nt && nr) || (!nt && !nr)) {
		return EIO;
	}
	if (!geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		b->dead = true;
		return EBUSY;
	}
	unsigned sent = 0, got = 0;
	int err = ETIMEDOUT;
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, nt ? 1u : 0u);
	nami_geni_wr(b->se, nr ? NAMI_GENI_RX_LEN : NAMI_GENI_TX_LEN, nr ? nr : nt);
	nami_geni_wr(b->se, NAMI_GENI_M_CMD0, ((nr ? 2u : 1u) << 27) | ((uint32_t)addr << 9) | (stretch ? 4u : 0u));

	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t irq = b->irq_last = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
		if (irq & GENI_I2C_ERRORS) {
			err = (irq & GENI_I2C_NACK) ? ENXIO : EIO;
			for (unsigned j = 0; j < 5000 && !(irq & NAMI_GENI_CMD_DONE); ++j) {
				delay(1);
				irq = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
			}
			if ((irq & NAMI_GENI_CMD_DONE) && !(nami_geni_rd(b->se, NAMI_GENI_STATUS) & NAMI_GENI_M_ACTIVE)) {
				nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, irq);
				return err;
			}
			break;
		}
		if (nt && !sent && (irq & NAMI_GENI_TX_WM_IRQ)) {
			for (unsigned w = 0; w * 4u < nt; ++w) {
				uint32_t word = 0;
				for (unsigned j = 0; j < 4 && w * 4u + j < nt; ++j) {
					word |= (uint32_t)tx[w * 4u + j] << (8u * j);
				}
				nami_geni_wr(b->se, NAMI_GENI_TX_FIFO, word);
			}
			sent = nt;
			nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
		}
		uint32_t count = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu;
		if (count > (nr > 8u ? b->rx_depth : 4u)) {
			err = EIO;
			break;
		}
		while (count--) {
			uint32_t word = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
			for (unsigned j = 0; j < 4 && got < nr; ++j) {
				rx[got++] = (uint8_t)(word >> (8u * j));
			}
		}
		if (irq & NAMI_GENI_CMD_DONE) {
			irq = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
			if (irq & GENI_I2C_ERRORS) {
				continue;
			}
			nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, irq);
			return (got == nr && sent == nt) ? 0 : EIO;
		}
		nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR,
		    irq & (NAMI_GENI_RX_WM_IRQ | NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ));
		delay(1);
	}
	geni_abort_locked(b);
	return err;
}

int
nami_geni_i2c_xfer(struct nami_geni_bus *b, uint8_t addr, const uint8_t *tx, unsigned nt,
    uint8_t *rx, unsigned nr)
{
	if (!b || (!nt && !nr) || nt > 64u || nr > 64u) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	if (!b->ready || b->dead) {
		lck_mtx_unlock(&b->mtx);
		return ENXIO;
	}
	if (nt && !geni_i2c_tx_check_locked(b, addr, tx, nt)) {
		lck_mtx_unlock(&b->mtx);
		return EPERM;
	}
	int err = 0;
	if (nt) {
		err = geni_i2c_msg_locked(b, addr, tx, nt, NULL, 0, nr != 0);
	}
	if (!err && nr) {
		err = geni_i2c_msg_locked(b, addr, NULL, 0, rx, nr, false);
	}
	lck_mtx_unlock(&b->mtx);
	return err;
}

/* ---- SPI bus ---- */

struct nami_geni_bus *
nami_geni_spi_open(const struct nami_geni_spi_cfg *cfg)
{
	if (!cfg || cfg->se_pa == 0) {
		return NULL;
	}
	struct nami_geni_bus *b = geni_bus_find_or_alloc(cfg->se_pa, cfg->name, NAMI_GENI_PROTO_SPI);
	if (!b) {
		return NULL;
	}
	lck_mtx_lock(&b->mtx);
	if (b->ready) {
		lck_mtx_unlock(&b->mtx);
		return b;
	}
	if (b->dead) {
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	if (!nami_geni_clocks_enable(&cfg->clk, b->name)) {
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	for (unsigned i = 0; i < cfg->npins && i < 4u; ++i) {
		(void)nami_gpio_cfg(cfg->pins[i], cfg->pin_func, NAMI_GPIO_PULL_NONE, cfg->pin_drive, false, false);
	}
	struct nami_geni_se_info info;
	if (!nami_geni_se_probe(cfg->se_pa, 0, NAMI_GENI_PROTO_SPI, b->name, &info) ||
	    info.tx_depth < 4u || info.rx_depth < 4u) {
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	b->se = info.se_va;
	b->tx_depth = info.tx_depth;
	b->rx_depth = info.rx_depth;
	b->fifo_words = info.tx_depth < info.rx_depth ? info.tx_depth : info.rx_depth;
	if (nami_geni_rd(b->se, NAMI_GENI_STATUS) & 0x1001u) {
		printf("NAMI GENI (%s): SPI SE busy\n", b->name);
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	nami_geni_se_fifo_common_init(b->se);
	nami_geni_wr(b->se, NAMI_GENI_LOOPBACK, nami_geni_rd(b->se, NAMI_GENI_LOOPBACK) & ~3u);
	nami_geni_wr(b->se, NAMI_GENI_SPI_DEMUX, cfg->cs & 3u);
	uint32_t cpha = nami_geni_rd(b->se, NAMI_GENI_SPI_CPHA);
	nami_geni_wr(b->se, NAMI_GENI_SPI_CPHA, cfg->cpha ? (cpha | 1u) : (cpha & ~1u));
	uint32_t cpol = nami_geni_rd(b->se, NAMI_GENI_SPI_CPOL);
	nami_geni_wr(b->se, NAMI_GENI_SPI_CPOL, cfg->cpol ? (cpol | 4u) : (cpol & ~4u));
	nami_geni_wr(b->se, NAMI_GENI_SPI_INV, 0);
	nami_geni_wr(b->se, NAMI_GENI_CLK_SEL, 0);
	uint32_t div = cfg->mclk_div ? cfg->mclk_div : 4u;
	nami_geni_wr(b->se, NAMI_GENI_M_CLK_CFG, (div << 4) | 1u);
	nami_geni_wr(b->se, NAMI_GENI_SPI_DELAY, 0);
	unsigned wbits = cfg->word_bits >= 4u ? cfg->word_bits : 8u;
	nami_geni_wr(b->se, NAMI_GENI_TX_WORD_LEN,
	    (nami_geni_rd(b->se, NAMI_GENI_TX_WORD_LEN) & ~0x3ffu) | (wbits - 4u));
	nami_geni_wr(b->se, NAMI_GENI_RX_WORD_LEN,
	    (nami_geni_rd(b->se, NAMI_GENI_RX_WORD_LEN) & ~0x3ffu) | (wbits - 4u));
	nami_geni_wr(b->se, NAMI_GENI_TX_TRANS_CFG, nami_geni_rd(b->se, NAMI_GENI_TX_TRANS_CFG) & ~1u);
	nami_geni_wr(b->se, NAMI_GENI_RX_TRANS_CFG, nami_geni_rd(b->se, NAMI_GENI_RX_TRANS_CFG) & ~1u);
	nami_geni_wr(b->se, NAMI_GENI_BYTE_GRAN, 0);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_RFR_WM, b->rx_depth - 2u);
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_EN, GENI_SPI_EVENTS);
	if ((nami_geni_rd(b->se, NAMI_GENI_TX_FIFO_STATUS) & 0xfffffffu) ||
	    (nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu)) {
		printf("NAMI GENI (%s): inherited SPI FIFO data\n", b->name);
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	b->ready = true;
	printf("NAMI GENI (%s): SPI ready (fw=%#x fifo=%u words div=%u)\n",
	    b->name, info.fw_rev, b->fifo_words, div);
	lck_mtx_unlock(&b->mtx);
	return b;
}

unsigned
nami_geni_spi_fifo_words(struct nami_geni_bus *b)
{
	return b ? b->fifo_words : 0;
}

int
nami_geni_spi_xfer_duplex(struct nami_geni_bus *b, const uint8_t *tx, uint8_t *rx,
    size_t len, uint32_t flags)
{
	(void)flags;
	if (!b || (!tx && !rx) || len == 0 || len > 0xffffffu) {
		return EINVAL;
	}
	bool do_tx = (tx != NULL);
	bool do_rx = (rx != NULL);
	unsigned total_words = (unsigned)((len + 3u) / 4u);
	lck_mtx_lock(&b->mtx);
	if (!b->ready || b->dead) {
		lck_mtx_unlock(&b->mtx);
		return EIO;
	}
	if (!geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return EBUSY;
	}
	unsigned tx_words_sent = 0;
	size_t got = 0;
	unsigned op = (do_tx && do_rx) ? GENI_SPI_TX_AND_RX
	    : (do_tx ? GENI_SPI_TX_ONLY : GENI_SPI_RX_ONLY);
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(b->se, NAMI_GENI_TX_LEN, do_tx ? (uint32_t)len : 0u);
	nami_geni_wr(b->se, NAMI_GENI_RX_LEN, do_rx ? (uint32_t)len : 0u);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, do_tx ? 1u : 0u);
	nami_geni_wr(b->se, NAMI_GENI_M_CMD0, op << 27);

	for (unsigned i = 0; i < 40000; ++i) {
		uint32_t irq = b->irq_last = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
		if (irq & GENI_SPI_ERRORS) {
			printf("NAMI GENI (%s): SPI xfer error op=%u irq=%#x\n", b->name, op, irq);
			break;
		}
		if (do_tx && tx_words_sent < total_words) {
			uint32_t tx_used = nami_geni_rd(b->se, NAMI_GENI_TX_FIFO_STATUS) & 0xfffffffu;
			while (tx_words_sent < total_words && tx_used < b->tx_depth) {
				uint32_t word = 0;
				size_t base = (size_t)tx_words_sent * 4u;
				for (unsigned j = 0; j < 4 && base + j < len; ++j) {
					word |= (uint32_t)tx[base + j] << (8u * j);
				}
				nami_geni_wr(b->se, NAMI_GENI_TX_FIFO, word);
				tx_words_sent++;
				tx_used++;
			}
			if (tx_words_sent >= total_words) {
				nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
			}
		}
		if (do_rx) {
			uint32_t count = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu;
			while (count-- && got < len) {
				uint32_t word = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
				for (unsigned j = 0; j < 4 && got < len; ++j) {
					rx[got++] = (uint8_t)(word >> (8u * j));
				}
			}
		}
		if (irq & NAMI_GENI_CMD_DONE) {
			if (do_rx && got < len) {
				uint32_t count = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu;
				while (count-- && got < len) {
					uint32_t word = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
					for (unsigned j = 0; j < 4 && got < len; ++j) {
						rx[got++] = (uint8_t)(word >> (8u * j));
					}
				}
			}
			nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, irq);
			if ((!do_tx || tx_words_sent == total_words) && (!do_rx || got == len)) {
				lck_mtx_unlock(&b->mtx);
				return 0;
			}
			if (do_rx && got < len) {
				continue; /* final RX words may land right after DONE */
			}
			break;
		}
		nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR,
		    irq & (NAMI_GENI_RX_WM_IRQ | NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ));
		delay(1);
	}
	printf("NAMI GENI (%s): SPI xfer op=%u len=%zu txw=%u/%u got=%zu irq=%#x status=%#x\n",
	    b->name, op, len, tx_words_sent, total_words, got,
	    nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS),
	    nami_geni_rd(b->se, NAMI_GENI_STATUS));
	geni_abort_locked(b);
	lck_mtx_unlock(&b->mtx);
	return EIO;
}

int
nami_geni_spi_xfer(struct nami_geni_bus *b, bool is_tx, uint8_t *buf, unsigned len)
{
	if (!b || !buf || len == 0) {
		return EINVAL;
	}
	unsigned words = (len + 3u) / 4u;
	if (words > b->fifo_words) {
		return EIO;
	}
	return nami_geni_spi_xfer_duplex(b, is_tx ? buf : NULL, is_tx ? NULL : buf, len, 0u);
}

/*
 * Board/SoC SE descriptor table (SM7250 / lito GCC vote/RCG/branch offsets & pins).
 * Peripheral drivers open their parent GENI SE by FDT physical address (or nami_pa_id_t)
 * without hardcoding SM7250 clock offsets or cross-calling each other.
 */
struct nami_geni_bus *
nami_geni_i2c_open_pa(uint64_t se_pa, uint32_t khz, bool latch_fail)
{
	if (se_pa == 0) {
		return NULL;
	}
	struct nami_geni_i2c_cfg cfg;
	bzero(&cfg, sizeof(cfg));
	cfg.se_pa = se_pa;
	cfg.khz = khz;
	cfg.latch_fail = latch_fail;
	cfg.name = "i2c";

	uint64_t se9_pa = 0, se7_pa = 0;
	(void)nami_soc_pa(NAMI_PA_HAPTICS_SE, &se9_pa);
	(void)nami_soc_pa(NAMI_PA_MIC_SE, &se7_pa);

	const char *soc = nami_board_soc();
	bool is_sm7250 = (soc && !strcmp(soc, "sm7250"));
	if (se9_pa != 0 && se_pa == se9_pa) {
		cfg.name = "se9";
		if (is_sm7250) {
			cfg.clk.vote_off = 0x52008u;
			cfg.clk.vote_bits = (0xfu << 18) | (1u << 25);
			cfg.clk.rcg_off = 0x183a0u;
			cfg.clk.branches[0] = 0x18004u;
			cfg.clk.branches[1] = 0x18008u;
			cfg.clk.branches[2] = 0x23138u;
			cfg.clk.branches[3] = 0x23140u;
			cfg.clk.branches[4] = 0x1839cu;
			cfg.clk.nbranches = 5u;
			cfg.pin_sda = 46u;
			cfg.pin_scl = 47u;
			cfg.pin_func = 1u;
		}
	} else if (se7_pa != 0 && se_pa == se7_pa) {
		cfg.name = "se7";
		if (is_sm7250) {
			cfg.clk.vote_off = 0x52008u;
			cfg.clk.vote_bits = (0xfu << 18) | (1u << 23);
			cfg.clk.rcg_off = 0x18140u;
			cfg.clk.branches[0] = 0x18004u;
			cfg.clk.branches[1] = 0x18008u;
			cfg.clk.branches[2] = 0x23138u;
			cfg.clk.branches[3] = 0x23140u;
			cfg.clk.branches[4] = 0x1813cu;
			cfg.clk.nbranches = 5u;
			cfg.pin_sda = 6u;
			cfg.pin_scl = 7u;
			cfg.pin_func = 1u;
		}
	}
	return nami_geni_i2c_open(&cfg);
}

struct nami_geni_bus *
nami_geni_i2c_open_se(nami_pa_id_t se_id, uint32_t khz, bool latch_fail)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return NULL;
	}
	return nami_geni_i2c_open_pa(se_pa, khz, latch_fail);
}

struct nami_geni_bus *
nami_geni_spi_open_pa(uint64_t se_pa, unsigned cs, bool cpol, bool cpha)
{
	if (se_pa == 0) {
		return NULL;
	}
	struct nami_geni_spi_cfg cfg;
	bzero(&cfg, sizeof(cfg));
	cfg.se_pa = se_pa;
	cfg.mclk_div = 4u;
	cfg.cpol = cpol;
	cfg.cpha = cpha;
	cfg.cs = cs;
	cfg.word_bits = 8u;
	cfg.name = "spi";

	uint64_t se0_pa = 0;
	(void)nami_soc_pa(NAMI_PA_TOUCH_SE, &se0_pa);
	const char *soc = nami_board_soc();
	bool is_sm7250 = (soc && !strcmp(soc, "sm7250"));
	if (se0_pa != 0 && se_pa == se0_pa) {
		cfg.name = "se0";
		if (is_sm7250) {
			cfg.clk.vote_off = 0x52008u;
			cfg.clk.vote_bits = 0x1fu << 6;
			cfg.clk.rcg_off = 0x17010u;
			cfg.clk.branches[0] = 0x17004u;
			cfg.clk.branches[1] = 0x17008u;
			cfg.clk.branches[2] = 0x1700cu;
			cfg.clk.nbranches = 3u;
			cfg.pins[0] = 42u;
			cfg.pins[1] = 43u;
			cfg.pins[2] = 44u;
			cfg.pins[3] = 45u;
			cfg.npins = 4u;
			cfg.pin_func = 1u;
			cfg.pin_drive = NAMI_GPIO_DRV_6MA;
		}
	}
	return nami_geni_spi_open(&cfg);
}

struct nami_geni_bus *
nami_geni_spi_open_se(nami_pa_id_t se_id)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return NULL;
	}
	return nami_geni_spi_open_pa(se_pa, 0u, true, true);
}

/* ---- Interrupt-driven UART registry (SYS-15) ---- */

extern int      sweet_btuart_open_k(void);
extern void     sweet_btuart_close_k(void);
extern int      sweet_btuart_set_baud_k(uint32_t baud);
extern int      sweet_btuart_set_os_k(uint32_t os);
extern void     sweet_btuart_set_flow_k(bool on);
extern int      sweet_btuart_drain_k(uint32_t ms);
extern void     sweet_btuart_flush_k(void);
extern int      sweet_btuart_read_k(uint8_t *buf, unsigned cap, unsigned *n, unsigned ms, bool nonblock);
extern int      sweet_btuart_write_k(const uint8_t *buf, unsigned n);
extern uint32_t sweet_btuart_os_k(void);
extern uint32_t sweet_btuart_baud_k(void);
extern int      sweet_btuart_sw_ctrl_k(void);

static const struct nami_geni_uart_ops geni_btuart_default_ops = {
	.open         = sweet_btuart_open_k,
	.close        = sweet_btuart_close_k,
	.set_baud     = sweet_btuart_set_baud_k,
	.set_os       = sweet_btuart_set_os_k,
	.set_flow     = sweet_btuart_set_flow_k,
	.drain        = sweet_btuart_drain_k,
	.flush        = sweet_btuart_flush_k,
	.read         = sweet_btuart_read_k,
	.write        = sweet_btuart_write_k,
	.get_os       = sweet_btuart_os_k,
	.get_baud     = sweet_btuart_baud_k,
	.read_sw_ctrl = sweet_btuart_sw_ctrl_k,
};

#define GENI_MAX_UARTS 4u
static struct {
	nami_pa_id_t                     se_id;
	const struct nami_geni_uart_ops *ops;
} geni_uarts[GENI_MAX_UARTS];
static unsigned geni_uart_n;

int
nami_geni_uart_register(nami_pa_id_t se_id, const struct nami_geni_uart_ops *ops)
{
	if (ops == NULL) {
		return EINVAL;
	}
	lck_mtx_lock(&geni_pool_mtx);
	for (unsigned i = 0; i < geni_uart_n; i++) {
		if (geni_uarts[i].se_id == se_id) {
			geni_uarts[i].ops = ops;
			lck_mtx_unlock(&geni_pool_mtx);
			return 0;
		}
	}
	if (geni_uart_n >= GENI_MAX_UARTS) {
		lck_mtx_unlock(&geni_pool_mtx);
		return ENOMEM;
	}
	geni_uarts[geni_uart_n].se_id = se_id;
	geni_uarts[geni_uart_n].ops = ops;
	geni_uart_n++;
	lck_mtx_unlock(&geni_pool_mtx);
	return 0;
}

const struct nami_geni_uart_ops *
nami_geni_uart_get(nami_pa_id_t se_id)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return NULL;
	}
	lck_mtx_lock(&geni_pool_mtx);
	for (unsigned i = 0; i < geni_uart_n; i++) {
		if (geni_uarts[i].se_id == se_id) {
			const struct nami_geni_uart_ops *ops = geni_uarts[i].ops;
			lck_mtx_unlock(&geni_pool_mtx);
			return ops;
		}
	}
	lck_mtx_unlock(&geni_pool_mtx);
	if (se_id == NAMI_PA_BT_UART_SE) {
		return &geni_btuart_default_ops;
	}
	return NULL;
}

/* ---- Vendor-neutral core/nami_bus.h I2C & SPI providers (SYS-45) ---- */

static void *
geni_bus_i2c_open(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	return nami_geni_i2c_open_pa(ctrl_pa, khz, (flags & NAMI_I2C_OPEN_LATCH_FAIL) != 0);
}

static int
geni_bus_i2c_xfer(void *bus_ptr, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	struct nami_geni_bus *b = (struct nami_geni_bus *)bus_ptr;
	if (!b || addr > 0x7fu || !msgs || nmsgs == 0) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	if (!b->ready || b->dead) {
		lck_mtx_unlock(&b->mtx);
		return ENXIO;
	}
	for (unsigned i = 0; i < nmsgs; ++i) {
		if (msgs[i].len == 0 || msgs[i].len > 64u || msgs[i].buf == NULL) {
			lck_mtx_unlock(&b->mtx);
			return EINVAL;
		}
		if (!(msgs[i].flags & NAMI_I2C_M_RD)) {
			if (!geni_i2c_tx_check_locked(b, (uint8_t)addr, msgs[i].buf, msgs[i].len)) {
				lck_mtx_unlock(&b->mtx);
				return EPERM;
			}
		}
	}
	int err = 0;
	for (unsigned i = 0; i < nmsgs && !err; ++i) {
		bool is_rd = (msgs[i].flags & NAMI_I2C_M_RD) != 0;
		bool stretch = (i + 1u < nmsgs) || ((msgs[i].flags & NAMI_I2C_M_NOSTOP) != 0);
		if (is_rd) {
			err = geni_i2c_msg_locked(b, (uint8_t)addr, NULL, 0, msgs[i].buf, msgs[i].len, stretch);
		} else {
			err = geni_i2c_msg_locked(b, (uint8_t)addr, msgs[i].buf, msgs[i].len, NULL, 0, stretch);
		}
	}
	lck_mtx_unlock(&b->mtx);
	return err;
}

static bool
geni_bus_ready(void *bus_ptr)
{
	return nami_geni_bus_ready((struct nami_geni_bus *)bus_ptr);
}

static int
geni_bus_i2c_set_khz(void *bus_ptr, uint32_t khz)
{
	return nami_geni_i2c_set_khz((struct nami_geni_bus *)bus_ptr, khz);
}

static uint32_t
geni_bus_i2c_get_khz(void *bus_ptr)
{
	return nami_geni_i2c_get_khz((struct nami_geni_bus *)bus_ptr);
}

static uint32_t
geni_bus_last_status(void *bus_ptr)
{
	return nami_geni_bus_last_irq((struct nami_geni_bus *)bus_ptr);
}

static int
geni_bus_i2c_require_filter(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	if (addr > 0x7fu) {
		return EINVAL;
	}
	return nami_geni_i2c_require_filter_pa(ctrl_pa, (uint8_t)addr, fn);
}

static const struct nami_i2c_ops qcom_geni_i2c_ops = {
	NAMI_OPS_INIT(NAMI_I2C_OPS_ABI_VERSION, struct nami_i2c_ops),
	.name              = "qcom-geni-i2c",
	.open_by_fdt_pa    = geni_bus_i2c_open,
	.close             = NULL,
	.xfer              = geni_bus_i2c_xfer,
	.ready             = geni_bus_ready,
	.set_khz           = geni_bus_i2c_set_khz,
	.get_khz           = geni_bus_i2c_get_khz,
	.last_status       = geni_bus_last_status,
	.require_tx_filter = geni_bus_i2c_require_filter,
};

static void *
geni_bus_spi_open(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	bool cpol = (mode_flags & NAMI_SPI_CPOL) != 0;
	bool cpha = (mode_flags & NAMI_SPI_CPHA) != 0;
	unsigned wbits = NAMI_SPI_GET_BITS(mode_flags);
	if (hz == 0 && wbits == 8u) {
		return nami_geni_spi_open_pa(ctrl_pa, cs, cpol, cpha);
	}
	struct nami_geni_spi_cfg cfg;
	bzero(&cfg, sizeof(cfg));
	cfg.se_pa = ctrl_pa;
	uint32_t div = 4u;
	if (hz > 0) {
		div = (19200000u + hz - 1u) / hz;
		if (div < 1u) {
			div = 1u;
		} else if (div > 0xfffu) {
			div = 0xfffu;
		}
	}
	cfg.mclk_div = div;
	cfg.cpol = cpol;
	cfg.cpha = cpha;
	cfg.cs = cs;
	cfg.word_bits = wbits >= 4u ? wbits : 8u;
	cfg.name = "spi";

	uint64_t se0_pa = 0;
	(void)nami_soc_pa(NAMI_PA_TOUCH_SE, &se0_pa);
	const char *soc = nami_board_soc();
	bool is_sm7250 = (soc && !strcmp(soc, "sm7250"));
	if (se0_pa != 0 && ctrl_pa == se0_pa) {
		cfg.name = "se0";
		if (is_sm7250) {
			cfg.clk.vote_off = 0x52008u;
			cfg.clk.vote_bits = 0x1fu << 6;
			cfg.clk.rcg_off = 0x17010u;
			cfg.clk.branches[0] = 0x17004u;
			cfg.clk.branches[1] = 0x17008u;
			cfg.clk.branches[2] = 0x1700cu;
			cfg.clk.nbranches = 3u;
			cfg.pins[0] = 42u;
			cfg.pins[1] = 43u;
			cfg.pins[2] = 44u;
			cfg.pins[3] = 45u;
			cfg.npins = 4u;
			cfg.pin_func = 1u;
			cfg.pin_drive = NAMI_GPIO_DRV_6MA;
		}
	}
	return nami_geni_spi_open(&cfg);
}

static int
geni_bus_spi_xfer(void *bus_ptr, const void *tx, void *rx, size_t len, uint32_t flags)
{
	return nami_geni_spi_xfer_duplex((struct nami_geni_bus *)bus_ptr,
	    (const uint8_t *)tx, (uint8_t *)rx, len, flags);
}

static size_t
geni_bus_spi_max_xfer_bytes(void *bus_ptr)
{
	return (size_t)nami_geni_spi_fifo_words((struct nami_geni_bus *)bus_ptr) * 4u;
}

static const struct nami_spi_ops qcom_geni_spi_ops = {
	NAMI_OPS_INIT(NAMI_SPI_OPS_ABI_VERSION, struct nami_spi_ops),
	.name           = "qcom-geni-spi",
	.open_by_fdt_pa = geni_bus_spi_open,
	.close          = NULL,
	.xfer           = geni_bus_spi_xfer,
	.ready          = geni_bus_ready,
	.max_xfer_bytes = geni_bus_spi_max_xfer_bytes,
};

static void
nami_geni_bus_startup(void)
{
	(void)nami_i2c_register(&qcom_geni_i2c_ops);
	(void)nami_spi_register(&qcom_geni_spi_ops);
}
NAMI_STARTUP_ENTRY(6, "qcom-geni-bus", nami_geni_bus_startup);

#endif /* ARM64_BOARD_CONFIG_NAMI */

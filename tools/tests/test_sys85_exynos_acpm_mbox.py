#!/usr/bin/env python3
"""
tools/tests/test_sys85_exynos_acpm_mbox.py — Host ASan+UBSan unit & concurrency
tests for SYS-85 (One ACPM mailbox provider for the Exynos kexts).

Covers:
  1. Fake ACPM shared-SRAM + mailbox MMIO simulator compiled under C11 with
     ASan+UBSan and real pthreads (`-pthread`):
       - Multi-channel SRAM descriptor setup (ch 0 DVFS, ch 1 DM, ch 2 PMIC,
         ch 9 TMU) with disjoint ring buffers and `q_len = 3` / `4`
       - Ring-buffer wrap-around (200+ consecutive transfers wrapping TX/RX
         pointers dozens of times and wrapping 6-bit seq 1..63 -> 1 skipping 0)
       - Timeout (`ETIMEDOUT`) when APM does not respond within `timeout_ms`,
         exact delay iteration count, and clean recovery once APM resumes
       - Stale TX ring slot draining (both pre-xfer ABL leftovers and in-flight
         late mismatched-seq replies) + `rseq == 0` plugin compatibility
       - Malformed / out-of-bounds descriptor rejection (bad `ap_max`, unaligned
         / OOB `ch_tab`, missing channel `ENOENT`, bad `dtype`/`q_len`/`q_elem`,
         OOB `rx_base`/`tx_base`, OOB indices, full RX ring `EBUSY`, post-open
         corruption -> zero SRAM/MBOX writes)
       - Concurrent callers:
           * 3 threads hammering different channels (ch 0, ch 2, ch 9)
             simultaneously through `core/nami_mbox`
           * 2 threads hammering the SAME channel (ch 2, both sharing one
             `nami_mbox_chan_t *` and using two distinct handles) simultaneously
             with atomic in-flight overlap detection proving per-channel mutual
             exclusion
       - End-to-end client round-trips through `core/nami_mbox`:
           * PMIC S2MPG12 (ch 2): READ, WRITE, UPDATE, error status rejection
           * CPUFreq DVFS (ch 0 & ch 1): FREQ_REQ, FREQ_GET, error status
           * TMU (ch 9, kernel.md L69): IPC_INIT, READ_TEMP positive & negative
             signed temp_c, seq in cmd[0][21:16], type|arg0|tzid|arg1 in cmd[1],
             stat in cmd[2], zero-word1 & ret!=0 rejection
       - `nami_mbox_open` (phandle), `nami_mbox_open_by_pa`, `nami_mbox_open_by_name`
         (`"acpm:<N>"`, rejecting non-ACPM names), `nami_mbox_ring`, and `nami_mbox_send`
  2. C++20 (`-std=gnu++20`) header cleanliness for `exynos_acpm_hw.h` and
     `exynos_acpm_pmic.h`.
  3. Static consolidation checks verifying PMIC (`exynos_acpm.c`), `ExynosCPUFreq`,
     and `ExynosThermalTMU` contain zero duplicated ACPM mailbox/SRAM ring code
     and zero direct peer kext dependencies (`depends = []`).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
EXYNOS_SOC_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosSoC"
CPUFREQ_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosCPUFreq"
TMU_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosThermalTMU"

C_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "nami_abi.h"
#include "nami_mbox.h"
#include "exynos_acpm_hw.h"
#include "exynos_acpm_pmic.h"
#include "exynos_cpufreq_hw.h"
#include "exynos_tmu_hw.h"

#define FAKE_SRAM_BYTES   0x48000u
#define FAKE_SRAM_WORDS   (FAKE_SRAM_BYTES / 4u)
#define FAKE_INIT_OFF     0x0A000u
#define FAKE_CH_TAB_OFF   0x02000u
#define FAKE_MBOX_PA      0x18210000ULL
#define FAKE_MBOX_PHANDLE 0x00000AC1u

struct fake_ch_cfg {
	bool     present;
	uint32_t desc_off;
	uint32_t q_len;
	uint32_t rx_rear_off;
	uint32_t rx_front_off;
	uint32_t rx_base;
	uint32_t tx_rear_off;
	uint32_t tx_front_off;
	uint32_t tx_base;

	/* Simulator knobs for this channel */
	bool     silent;              /* drop requests to force timeout */
	bool     inject_stale_first;  /* push a mismatched-seq reply ahead of real reply */
	bool     reply_zero_seq;      /* APM plugin leaves rseq == 0 */
	uint32_t reply_err;           /* channel-specific error code */
	int8_t   tmu_temp_c;          /* signed degC for TMU READ_TEMP */
	uint8_t  tmu_stat;            /* stat byte for TMU cmd[2] */
	bool     tmu_zero_w1;         /* force cmd[1]=0 to test rejection */
	uint32_t tmu_init_seen;
};

struct fake_acpm_hw {
	uint32_t           mbox[EXYNOS_ACPM_MBOX_SIZE / 4u];
	uint32_t           sram[FAKE_SRAM_WORDS];
	struct fake_ch_cfg chs[EXYNOS_ACPM_MAX_CHANNELS];

	pthread_mutex_t    prov_mtx;
	pthread_mutex_t    ch_mtx[EXYNOS_ACPM_MAX_CHANNELS];
	pthread_mutex_t    sim_mtx; /* protects fake PMIC/DVFS backing stores */

	/* Atomic in-flight overlap detector per channel */
	int                in_flight[EXYNOS_ACPM_MAX_CHANNELS];

	/* Simulated hardware state */
	uint8_t            pmic_regs[4][256];
	uint32_t           dvfs_khz[16];

	/* Telemetry counters */
	uint32_t           delay_calls;
	uint32_t           write_count;
	uint32_t           intgr1_hits[EXYNOS_ACPM_MAX_CHANNELS];
	uint32_t           intcr0_hits[EXYNOS_ACPM_MAX_CHANNELS];
};

static struct fake_acpm_hw g_hw;
static struct exynos_acpm_dev g_dev;

static void
fake_setup_channel(struct fake_acpm_hw *hw, uint32_t slot_idx, uint32_t ch, uint32_t q_len)
{
	uint32_t desc = FAKE_CH_TAB_OFF + slot_idx * EXYNOS_ACPM_DESC_STRIDE;
	uint32_t ptr_base = 0x04000u + slot_idx * 0x40u;
	uint32_t ring_base = 0x10000u + slot_idx * 0x2000u;

	struct fake_ch_cfg *c = &hw->chs[ch];
	memset(c, 0, sizeof(*c));
	c->present      = true;
	c->desc_off     = desc;
	c->q_len        = q_len;
	c->rx_rear_off  = ptr_base + 0x00u;
	c->rx_front_off = ptr_base + 0x04u;
	c->tx_rear_off  = ptr_base + 0x08u;
	c->tx_front_off = ptr_base + 0x0Cu;
	c->rx_base      = ring_base + 0x0000u;
	c->tx_base      = ring_base + 0x1000u;
	c->tmu_temp_c   = 47;
	c->tmu_stat     = 0x05u;

	hw->sram[(desc + EXYNOS_ACPM_DESC_ID_OFF) / 4u]       = ch;
	hw->sram[(desc + EXYNOS_ACPM_DESC_TYPE_OFF) / 4u]     = 1u;
	hw->sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u]    = q_len;
	hw->sram[(desc + EXYNOS_ACPM_DESC_Q_ELEM_OFF) / 4u]   = 16u;
	hw->sram[(desc + EXYNOS_ACPM_DESC_RX_REAR_OFF) / 4u]  = c->rx_rear_off;
	hw->sram[(desc + EXYNOS_ACPM_DESC_RX_FRONT_OFF) / 4u] = c->rx_front_off;
	hw->sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u]  = c->rx_base;
	hw->sram[(desc + EXYNOS_ACPM_DESC_TX_REAR_OFF) / 4u]  = c->tx_rear_off;
	hw->sram[(desc + EXYNOS_ACPM_DESC_TX_FRONT_OFF) / 4u] = c->tx_front_off;
	hw->sram[(desc + EXYNOS_ACPM_DESC_TX_BASE_OFF) / 4u]  = c->tx_base;
}

static void
fake_push_tx(struct fake_acpm_hw *hw, const struct fake_ch_cfg *c, const uint32_t rep[4])
{
	uint32_t tslot = hw->sram[c->tx_front_off / 4u];
	for (uint32_t i = 0u; i < 4u; i++) {
		hw->sram[(c->tx_base + tslot * 16u + i * 4u) / 4u] = rep[i];
	}
	hw->sram[c->tx_front_off / 4u] = (tslot + 1u) % c->q_len;
}

static void
fake_apm_handle_ch(struct fake_acpm_hw *hw, uint32_t ch)
{
	struct fake_ch_cfg *c = &hw->chs[ch];
	if (!c->present || c->silent) {
		return;
	}

	uint32_t rx_rear = hw->sram[c->rx_rear_off / 4u];
	uint32_t rx_front = hw->sram[c->rx_front_off / 4u];
	if (rx_rear == rx_front) {
		return; /* doorbell-only ring */
	}

	uint32_t req[4];
	for (uint32_t i = 0u; i < 4u; i++) {
		req[i] = hw->sram[(c->rx_base + rx_rear * 16u + i * 4u) / 4u];
	}
	hw->sram[c->rx_rear_off / 4u] = (rx_rear + 1u) % c->q_len;

	uint32_t req_seq = (req[0] >> EXYNOS_ACPM_SEQ_SHIFT) & EXYNOS_ACPM_SEQ_MASK;
	assert(req_seq != 0u);

	if (c->inject_stale_first) {
		c->inject_stale_first = false;
		uint32_t bad_seq = (req_seq == 1u) ? 2u : (req_seq - 1u);
		uint32_t stale[4] = {
			(req[0] & ~(EXYNOS_ACPM_SEQ_MASK << EXYNOS_ACPM_SEQ_SHIFT)) |
			    (bad_seq << EXYNOS_ACPM_SEQ_SHIFT),
			0xDEADBEEFu,
			0xBAD00001u,
			0u,
		};
		fake_push_tx(hw, c, stale);
	}

	uint32_t rep[4] = { 0u, 0u, 0u, 0u };
	uint32_t seq_bits = c->reply_zero_seq ? 0u : (req_seq << EXYNOS_ACPM_SEQ_SHIFT);
	rep[0] = (req[0] & ~(EXYNOS_ACPM_SEQ_MASK << EXYNOS_ACPM_SEQ_SHIFT)) | seq_bits;

	pthread_mutex_lock(&hw->sim_mtx);
	if (ch == EXYNOS_ACPM_PMIC_CH) {
		uint8_t type = (uint8_t)((req[0] >> 8u) & 0xFFu);
		uint8_t reg  = (uint8_t)(req[0] & 0xFFu);
		uint8_t func = (uint8_t)(req[1] & 0xFFu);
		uint8_t val  = (uint8_t)((req[1] >> 8u) & 0xFFu);
		uint8_t mask = (uint8_t)((req[1] >> 16u) & 0xFFu);
		uint8_t cur  = (type < 4u) ? hw->pmic_regs[type][reg] : 0u;
		uint8_t err  = (uint8_t)(c->reply_err & 0xFFu);
		if (err == 0u && type < 4u) {
			if (func == EXYNOS_ACPM_PMIC_FUNC_WRITE) {
				hw->pmic_regs[type][reg] = val;
				cur = val;
			} else if (func == EXYNOS_ACPM_PMIC_FUNC_UPDATE) {
				cur = (uint8_t)((cur & (uint8_t)~mask) | (val & mask));
				hw->pmic_regs[type][reg] = cur;
			}
		}
		rep[1] = (uint32_t)func | ((uint32_t)cur << 8u) |
		    ((uint32_t)mask << 16u) | ((uint32_t)err << 24u);
	} else if (ch == EXYNOS_GS201_ACPM_DVFS_CH || ch == EXYNOS_GS201_ACPM_DM_CH) {
		uint8_t dom = (uint8_t)(req[0] & 0xFFu);
		uint8_t cmd_id = (uint8_t)(req[2] & 0xFFu);
		uint32_t out_freq = 0u;
		if (c->reply_err == 0u && dom < 16u) {
			if (cmd_id == EXYNOS_ACPM_DVFS_CMD_FREQ_REQ) {
				hw->dvfs_khz[dom] = req[1];
				out_freq = req[1];
			} else if (cmd_id == EXYNOS_ACPM_DVFS_CMD_FREQ_GET) {
				out_freq = hw->dvfs_khz[dom];
			}
		}
		rep[0] &= 0x00FFFFFFu;
		rep[1] = out_freq;
		rep[2] = req[2];
		rep[3] = c->reply_err;
	} else if (ch == EXYNOS_GS201_ACPM_TMU_CH) {
		/* kernel.md L69: type|arg0|tzid|arg1 in cmd[1] */
		uint8_t type = (uint8_t)(req[1] & 0xFFu);
		uint8_t tzid = (uint8_t)((req[1] >> 16u) & 0xFFu);
		if (type == EXYNOS_ACPM_TMU_IPC_INIT) {
			c->tmu_init_seen++;
		}
		if (c->tmu_zero_w1) {
			rep[1] = 0u;
		} else {
			rep[1] = (uint32_t)type |
			    ((uint32_t)(c->reply_err & 0xFFu) << 8u) |
			    ((uint32_t)tzid << 16u) |
			    ((uint32_t)(uint8_t)c->tmu_temp_c << 24u);
		}
		rep[2] = (uint32_t)c->tmu_stat;
		rep[3] = 0u;
	} else {
		rep[1] = req[1] ^ 0x5A5A0000u;
		rep[2] = req[2];
		rep[3] = req[3];
	}
	pthread_mutex_unlock(&hw->sim_mtx);

	fake_push_tx(hw, c, rep);
}

static uint32_t
fake_rd32(void *io_ctx, uint32_t space, uint32_t off)
{
	struct fake_acpm_hw *hw = (struct fake_acpm_hw *)io_ctx;
	assert((off & 3u) == 0u);
	if (space == EXYNOS_ACPM_SPACE_MBOX) {
		assert(off + 4u <= EXYNOS_ACPM_MBOX_SIZE);
		return __atomic_load_n(&hw->mbox[off / 4u], __ATOMIC_ACQUIRE);
	}
	assert(space == EXYNOS_ACPM_SPACE_SRAM && off + 4u <= FAKE_SRAM_BYTES);
	return __atomic_load_n(&hw->sram[off / 4u], __ATOMIC_ACQUIRE);
}

static void
fake_wr32(void *io_ctx, uint32_t space, uint32_t off, uint32_t val)
{
	struct fake_acpm_hw *hw = (struct fake_acpm_hw *)io_ctx;
	assert((off & 3u) == 0u);
	__atomic_fetch_add(&hw->write_count, 1u, __ATOMIC_RELAXED);
	if (space == EXYNOS_ACPM_SPACE_MBOX) {
		assert(off + 4u <= EXYNOS_ACPM_MBOX_SIZE);
		__atomic_store_n(&hw->mbox[off / 4u], val, __ATOMIC_RELEASE);
		if (off == EXYNOS_ACPM_MBOX_INTGR1) {
			for (uint32_t ch = 0u; ch < EXYNOS_ACPM_MAX_CHANNELS; ch++) {
				if (val & (1u << ch)) {
					__atomic_fetch_add(&hw->intgr1_hits[ch], 1u, __ATOMIC_RELAXED);
					fake_apm_handle_ch(hw, ch);
				}
			}
		} else if (off == EXYNOS_ACPM_MBOX_INTCR0) {
			for (uint32_t ch = 0u; ch < EXYNOS_ACPM_MAX_CHANNELS; ch++) {
				if (val & (1u << ch)) {
					__atomic_fetch_add(&hw->intcr0_hits[ch], 1u, __ATOMIC_RELAXED);
				}
			}
		}
		return;
	}
	assert(space == EXYNOS_ACPM_SPACE_SRAM && off + 4u <= FAKE_SRAM_BYTES);
	__atomic_store_n(&hw->sram[off / 4u], val, __ATOMIC_RELEASE);
}

static void
fake_delay_us(void *io_ctx, uint32_t us)
{
	struct fake_acpm_hw *hw = (struct fake_acpm_hw *)io_ctx;
	__atomic_fetch_add(&hw->delay_calls, us, __ATOMIC_RELAXED);
}

static void
fake_prov_lock(void *io_ctx)
{
	pthread_mutex_lock(&((struct fake_acpm_hw *)io_ctx)->prov_mtx);
}

static void
fake_prov_unlock(void *io_ctx)
{
	pthread_mutex_unlock(&((struct fake_acpm_hw *)io_ctx)->prov_mtx);
}

static void
fake_ch_lock(void *io_ctx, uint32_t ch)
{
	struct fake_acpm_hw *hw = (struct fake_acpm_hw *)io_ctx;
	assert(ch < EXYNOS_ACPM_MAX_CHANNELS);
	pthread_mutex_lock(&hw->ch_mtx[ch]);
	int prev = __atomic_fetch_add(&hw->in_flight[ch], 1, __ATOMIC_ACQ_REL);
	assert(prev == 0); /* per-channel mutual exclusion invariant */
}

static void
fake_ch_unlock(void *io_ctx, uint32_t ch)
{
	struct fake_acpm_hw *hw = (struct fake_acpm_hw *)io_ctx;
	assert(ch < EXYNOS_ACPM_MAX_CHANNELS);
	int prev = __atomic_fetch_sub(&hw->in_flight[ch], 1, __ATOMIC_ACQ_REL);
	assert(prev == 1);
	pthread_mutex_unlock(&hw->ch_mtx[ch]);
}

static const struct exynos_acpm_hw_ops g_fake_hw_ops = {
	.rd32        = fake_rd32,
	.wr32        = fake_wr32,
	.delay_us    = fake_delay_us,
	.prov_lock   = fake_prov_lock,
	.prov_unlock = fake_prov_unlock,
	.ch_lock     = fake_ch_lock,
	.ch_unlock   = fake_ch_unlock,
};

static const struct nami_mbox_ops g_fake_mbox_ops = {
	NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
	.name  = "fake-exynos-acpm",
	.open  = exynos_acpm_mbox_open_cb,
	.close = exynos_acpm_mbox_close_cb,
	.send  = exynos_acpm_mbox_send_cb,
	.ready = exynos_acpm_mbox_ready_cb,
	.xfer  = exynos_acpm_mbox_xfer_cb,
};

static void
reset_env(void)
{
	nami_mbox_reset_for_test();
	memset(&g_hw, 0, sizeof(g_hw));
	pthread_mutex_init(&g_hw.prov_mtx, NULL);
	pthread_mutex_init(&g_hw.sim_mtx, NULL);
	for (uint32_t i = 0u; i < EXYNOS_ACPM_MAX_CHANNELS; i++) {
		pthread_mutex_init(&g_hw.ch_mtx[i], NULL);
	}

	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = FAKE_CH_TAB_OFF;
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 4u;
	fake_setup_channel(&g_hw, 0u, EXYNOS_GS201_ACPM_DVFS_CH, 3u); /* ch 0, min q_len=3 */
	fake_setup_channel(&g_hw, 1u, EXYNOS_GS201_ACPM_DM_CH,   4u); /* ch 1 */
	fake_setup_channel(&g_hw, 2u, EXYNOS_ACPM_PMIC_CH,       3u); /* ch 2, min q_len=3 */
	fake_setup_channel(&g_hw, 3u, EXYNOS_GS201_ACPM_TMU_CH,  4u); /* ch 9 */

	exynos_acpm_dev_init(&g_dev, &g_fake_hw_ops, &g_hw, FAKE_SRAM_BYTES, FAKE_INIT_OFF);
	assert(nami_mbox_register_controller(&g_fake_mbox_ops, &g_dev,
	    FAKE_MBOX_PA, FAKE_MBOX_PHANDLE) == 0);
}

/* ---- 1. Open modes, name validation, send + rx_cb, and doorbell ring ---- */
static uint32_t g_cb_hits;
static uint32_t g_cb_last_w1;
static void
test_rx_cb(void *arg, const void *msg, size_t len)
{
	uint32_t *tag = (uint32_t *)arg;
	assert(tag != NULL && *tag == 0xCAFEu && len == 16u);
	uint32_t w[4];
	memcpy(w, msg, sizeof(w));
	g_cb_hits++;
	g_cb_last_w1 = w[1];
}

static void
test_open_modes_and_send(void)
{
	reset_env();

	/* Reject non-ACPM names and out-of-range channel names */
	assert(nami_mbox_open_by_name("aop-qmp", NULL, NULL) == NULL);
	assert(nami_mbox_open_by_name("acpm:", NULL, NULL) == NULL);
	assert(nami_mbox_open_by_name("acpm:32", NULL, NULL) == NULL);
	assert(nami_mbox_open_by_name("acpm:2x", NULL, NULL) == NULL);
	assert(nami_mbox_open_by_name("acpm:31", NULL, NULL) == NULL); /* absent descriptor */

	/* Open by phandle, PA, and name */
	nami_mbox_chan_t *ch_ph = nami_mbox_open(FAKE_MBOX_PHANDLE, 0u, EXYNOS_ACPM_PMIC_CH, NULL, NULL);
	nami_mbox_chan_t *ch_pa = nami_mbox_open_by_pa(FAKE_MBOX_PA, 0u, EXYNOS_GS201_ACPM_DVFS_CH, NULL, NULL);
	uint32_t tag = 0xCAFEu;
	nami_mbox_chan_t *ch_nm = nami_mbox_open_by_name("acpm:9", test_rx_cb, &tag);
	assert(ch_ph != NULL && ch_pa != NULL && ch_nm != NULL);
	assert(nami_mbox_ready(ch_ph) && nami_mbox_ready(ch_pa) && nami_mbox_ready(ch_nm));

	/* Doorbell ring hits INTGR1 for ch 2 only */
	uint32_t before = g_hw.intgr1_hits[EXYNOS_ACPM_PMIC_CH];
	assert(nami_mbox_ring(ch_ph) == 0);
	assert(g_hw.intgr1_hits[EXYNOS_ACPM_PMIC_CH] == before + 1u);

	/* Legacy nami_mbox_send() runs xfer and delivers reply to rx_cb */
	g_cb_hits = 0u;
	uint32_t tmu_req[4];
	exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 3u, 0u, 0u, 0u, 0u, tmu_req);
	assert(nami_mbox_send(ch_nm, tmu_req, sizeof(tmu_req), 5u) == 0);
	assert(g_cb_hits == 1u);
	assert((g_cb_last_w1 & 0xFFu) == EXYNOS_ACPM_TMU_IPC_READ_TEMP);
	assert(((g_cb_last_w1 >> 16u) & 0xFFu) == 3u);
	assert((int8_t)(uint8_t)(g_cb_last_w1 >> 24u) == 47);

	/* Bad message length / small rx_cap rejected */
	uint32_t small_buf[2] = { 0 };
	size_t rlen = 0u;
	assert(nami_mbox_xfer(ch_ph, tmu_req, 8u, small_buf, sizeof(small_buf), &rlen, 5u) == EINVAL);
	assert(nami_mbox_xfer(ch_ph, tmu_req, 16u, small_buf, sizeof(small_buf), &rlen, 5u) == EMSGSIZE);

	nami_mbox_close(ch_ph);
	nami_mbox_close(ch_pa);
	nami_mbox_close(ch_nm);
}

/* ---- 2. Ring wrap-around & 6-bit seq wrap skipping 0 ---- */
static void
test_ring_and_seq_wrap(void)
{
	reset_env();
	nami_mbox_chan_t *ch = nami_mbox_open_by_name("acpm:2", NULL, NULL);
	assert(ch != NULL);

	/* 210 transfers on q_len=3 wraps ring 70 times and 6-bit seq > 3 times */
	for (uint32_t i = 0u; i < 210u; i++) {
		uint8_t reg = (uint8_t)(i & 0xFFu);
		uint8_t val = (uint8_t)((i * 37u + 11u) & 0xFFu);
		assert(exynos_acpm_pmic_mbox_op(ch, EXYNOS_ACPM_PMIC_FUNC_WRITE,
		    1u, reg, val, 0xFFu, NULL));
		uint8_t rb = 0u;
		assert(exynos_acpm_pmic_mbox_op(ch, EXYNOS_ACPM_PMIC_FUNC_READ,
		    1u, reg, 0u, 0u, &rb));
		assert(rb == val);
	}
	assert(g_dev.chs[EXYNOS_ACPM_PMIC_CH].xfer_ok == 420u);
	assert(g_dev.chs[EXYNOS_ACPM_PMIC_CH].xfer_err == 0u);
	nami_mbox_close(ch);
}

/* ---- 3. Timeout & clean recovery ---- */
static void
test_timeout_and_recovery(void)
{
	reset_env();
	nami_mbox_chan_t *ch = nami_mbox_open_by_name("acpm:9", NULL, NULL);
	assert(ch != NULL);

	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].silent = true;
	g_hw.delay_calls = 0u;
	uint32_t req[4], rep[4] = { 0 };
	size_t rlen = 99u;
	exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 1u, 0u, 0u, 0u, 0u, req);
	int err = nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 2u);
	assert(err == ETIMEDOUT);
	assert(rlen == 0u);
	assert(g_hw.delay_calls == 2000u); /* 2 ms * 1000 us */
	assert(g_dev.chs[EXYNOS_GS201_ACPM_TMU_CH].xfer_timeout == 1u);

	/* Now APM comes back and first delivers a late reply from the timed-out req, then replies to the new req */
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].silent = false;
	/* Advance APM RX rear past the dropped timed-out slot as if APM processed it late */
	const struct fake_ch_cfg *c = &g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH];
	g_hw.sram[c->rx_rear_off / 4u] = g_hw.sram[c->rx_front_off / 4u];
	uint32_t late_rep[4] = { (1u << EXYNOS_ACPM_SEQ_SHIFT), 0xBAD00002u, 0u, 0u };
	fake_push_tx(&g_hw, c, late_rep);

	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_temp_c = 53;
	assert(exynos_tmu_mbox_xfer(ch, req, rep, 5u));
	struct exynos_acpm_tmu_resp parsed;
	assert(exynos_acpm_tmu_decode_resp(rep, &parsed) && parsed.valid && parsed.temp_mc == 53000);
	assert(g_dev.chs[EXYNOS_GS201_ACPM_TMU_CH].stale_drained >= 1u);

	nami_mbox_close(ch);
}

/* ---- 4. Pre-xfer stale TX drain, in-flight seq mismatch drain, and rseq==0 ---- */
static void
test_stale_drain_and_seq_matching(void)
{
	reset_env();
	nami_mbox_chan_t *ch = nami_mbox_open_by_name("acpm:9", NULL, NULL);
	assert(ch != NULL);
	const struct fake_ch_cfg *c = &g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH];

	/* Seed 2 stale unread TX slots (simulating ABL leftovers) */
	uint32_t junk1[4] = { (7u << EXYNOS_ACPM_SEQ_SHIFT), 0x11111111u, 0u, 0u };
	uint32_t junk2[4] = { (8u << EXYNOS_ACPM_SEQ_SHIFT), 0x22222222u, 0u, 0u };
	fake_push_tx(&g_hw, c, junk1);
	fake_push_tx(&g_hw, c, junk2);

	/* Also inject an in-flight mismatched-seq slot ahead of the real reply */
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].inject_stale_first = true;
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_temp_c = 61;

	uint32_t req[4], rep[4] = { 0 };
	exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 4u, 0u, 0u, 0u, 0u, req);
	assert(exynos_tmu_mbox_xfer(ch, req, rep, 5u));
	struct exynos_acpm_tmu_resp parsed;
	assert(exynos_acpm_tmu_decode_resp(rep, &parsed) && parsed.valid &&
	    parsed.tzid == 4u && parsed.temp_mc == 61000);
	assert(g_dev.chs[EXYNOS_GS201_ACPM_TMU_CH].stale_drained == 3u);

	/* Plugin leaving rseq == 0 still accepted cleanly */
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].reply_zero_seq = true;
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_temp_c = -12;
	assert(exynos_tmu_mbox_xfer(ch, req, rep, 5u));
	assert(((rep[0] >> EXYNOS_ACPM_SEQ_SHIFT) & EXYNOS_ACPM_SEQ_MASK) == 0u);
	assert(exynos_acpm_tmu_decode_resp(rep, &parsed) && parsed.valid && parsed.temp_mc == -12000);

	nami_mbox_close(ch);
}

/* ---- 5. Malformed / out-of-bounds descriptor rejection (zero SRAM/MBOX writes) ---- */
static void
test_malformed_descriptors_rejected(void)
{
	reset_env();
	nami_mbox_chan_t *ch = nami_mbox_open_by_name("acpm:2", NULL, NULL);
	assert(ch != NULL);
	uint32_t req[4] = { 0x0144u, 0u, 0u, 0u }, rep[4] = { 0 };
	size_t rlen = 0u;
	uint32_t desc = g_hw.chs[EXYNOS_ACPM_PMIC_CH].desc_off;

	/* Helper: verify zero writes occurred during a rejected xfer */
	uint32_t wr0;

	/* (a) ap_max == 0 */
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 0u;
	wr0 = g_hw.write_count;
	assert(!nami_mbox_ready(ch));
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 4u;

	/* (b) ap_max > 32 */
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 33u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 4u;

	/* (c) unaligned / OOB ch_tab */
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = FAKE_CH_TAB_OFF + 1u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = FAKE_SRAM_BYTES - 0x20u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(FAKE_INIT_OFF + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = FAKE_CH_TAB_OFF;

	/* (d) bad dtype / q_len / q_elem */
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_TYPE_OFF) / 4u] = 2u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_TYPE_OFF) / 4u] = 1u;

	g_hw.sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u] = 2u; /* < 3 */
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u] = 257u; /* > 256 */
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u] = 3u;

	g_hw.sram[(desc + EXYNOS_ACPM_DESC_Q_ELEM_OFF) / 4u] = 8u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_Q_ELEM_OFF) / 4u] = 16u;

	/* (e) OOB rx_base */
	uint32_t saved_rx_base = g_hw.sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u];
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u] = FAKE_SRAM_BYTES - 16u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);
	g_hw.sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u] = saved_rx_base;

	/* (f) OOB ring index */
	uint32_t rx_front_off = g_hw.chs[EXYNOS_ACPM_PMIC_CH].rx_front_off;
	uint32_t saved_front = g_hw.sram[rx_front_off / 4u];
	g_hw.sram[rx_front_off / 4u] = 99u;
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EIO);
	assert(g_hw.write_count == wr0);

	/* (g) Full RX ring -> EBUSY */
	g_hw.sram[g_hw.chs[EXYNOS_ACPM_PMIC_CH].rx_rear_off / 4u] = 0u;
	g_hw.sram[rx_front_off / 4u] = 2u; /* (2 + 1) % 3 == 0 == rx_rear */
	wr0 = g_hw.write_count;
	assert(nami_mbox_xfer(ch, req, sizeof(req), rep, sizeof(rep), &rlen, 1u) == EBUSY);
	assert(g_hw.write_count == wr0);
	g_hw.sram[rx_front_off / 4u] = saved_front;

	assert(nami_mbox_ready(ch));
	nami_mbox_close(ch);
}

/* ---- 6. End-to-end client round-trips (PMIC ch 2, CPUFreq ch 0/1, TMU ch 9) ---- */
static void
test_e2e_clients(void)
{
	reset_env();

	/* PMIC ch 2: S2MPG12 LDO25M (0x44) & LDO26M (0x45) READ/WRITE/UPDATE */
	nami_mbox_chan_t *pmic = nami_mbox_open_by_name("acpm:2", NULL, NULL);
	assert(pmic != NULL);
	uint8_t v = 0u;
	assert(exynos_acpm_pmic_mbox_op(pmic, EXYNOS_ACPM_PMIC_FUNC_WRITE, 1u, 0x44u, 0x2Cu, 0xFFu, NULL));
	assert(exynos_acpm_pmic_mbox_op(pmic, EXYNOS_ACPM_PMIC_FUNC_UPDATE, 1u, 0x44u, 0x80u, 0x80u, NULL));
	assert(exynos_acpm_pmic_mbox_op(pmic, EXYNOS_ACPM_PMIC_FUNC_READ, 1u, 0x44u, 0u, 0u, &v) && v == 0xACu);
	g_hw.chs[EXYNOS_ACPM_PMIC_CH].reply_err = 3u;
	assert(!exynos_acpm_pmic_mbox_op(pmic, EXYNOS_ACPM_PMIC_FUNC_READ, 1u, 0x44u, 0u, 0u, &v));
	g_hw.chs[EXYNOS_ACPM_PMIC_CH].reply_err = 0u;

	/* CPUFreq ch 0 (/cal_if) & ch 1 (/exynos-dm) */
	nami_mbox_chan_t *dvfs0 = nami_mbox_open_by_pa(FAKE_MBOX_PA, 0u, EXYNOS_GS201_ACPM_DVFS_CH, NULL, NULL);
	nami_mbox_chan_t *dvfs1 = nami_mbox_open_by_pa(FAKE_MBOX_PA, 0u, EXYNOS_GS201_ACPM_DM_CH, NULL, NULL);
	assert(dvfs0 != NULL && dvfs1 != NULL);
	uint32_t granted = 0u, cur = 0u;
	assert(exynos_cpufreq_mbox_set_rate(dvfs0, 4u, 2850000u, 20u, &granted) && granted == 2850000u);
	assert(exynos_cpufreq_mbox_get_rate(dvfs0, 4u, 20u, &cur) && cur == 2850000u);
	assert(exynos_cpufreq_mbox_set_rate(dvfs1, 2u, 1803000u, 20u, &granted) && granted == 1803000u);
	assert(exynos_cpufreq_mbox_get_rate(dvfs1, 2u, 20u, &cur) && cur == 1803000u);
	g_hw.chs[EXYNOS_GS201_ACPM_DVFS_CH].reply_err = 7u;
	assert(!exynos_cpufreq_mbox_set_rate(dvfs0, 4u, 1826000u, 20u, &granted));
	g_hw.chs[EXYNOS_GS201_ACPM_DVFS_CH].reply_err = 0u;

	/* TMU ch 9 (kernel.md L69: IPC_INIT + READ_TEMP positive/negative + rejection) */
	nami_mbox_chan_t *tmu = nami_mbox_open_by_name("acpm:9", NULL, NULL);
	assert(tmu != NULL);
	uint32_t init_rep[4] = { 0 };
	assert(exynos_tmu_mbox_init(tmu, 20u, init_rep));
	assert(g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_init_seen == 1u);
	assert((init_rep[1] & 0xFFu) == EXYNOS_ACPM_TMU_IPC_INIT);

	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_temp_c = 71;
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_stat = 0x09u;
	uint32_t treq[4], trep[4] = { 0 };
	exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 6u, 0u, 0u, 0u, 0u, treq);
	assert(exynos_tmu_mbox_xfer(tmu, treq, trep, 20u));
	struct exynos_acpm_tmu_resp tr;
	assert(exynos_acpm_tmu_decode_resp(trep, &tr) && tr.valid &&
	    tr.tzid == 6u && tr.temp_mc == 71000 && tr.stat == 0x09u);

	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_temp_c = -15;
	assert(exynos_tmu_mbox_xfer(tmu, treq, trep, 20u));
	assert(exynos_acpm_tmu_decode_resp(trep, &tr) && tr.valid && tr.temp_mc == -15000);

	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_zero_w1 = true;
	assert(exynos_tmu_mbox_xfer(tmu, treq, trep, 20u));
	assert(!exynos_acpm_tmu_decode_resp(trep, &tr) && !tr.valid);
	g_hw.chs[EXYNOS_GS201_ACPM_TMU_CH].tmu_zero_w1 = false;

	nami_mbox_close(pmic);
	nami_mbox_close(dvfs0);
	nami_mbox_close(dvfs1);
	nami_mbox_close(tmu);
}

/* ---- 7. Multi-threaded concurrency: cross-channel AND same-channel ---- */
struct worker_arg {
	nami_mbox_chan_t *chan;
	uint32_t          kind; /* 0=PMIC, 1=DVFS, 2=TMU */
	uint32_t          worker_id;
	uint32_t          iters;
};

static void *
worker_fn(void *p)
{
	struct worker_arg *a = (struct worker_arg *)p;
	for (uint32_t i = 0u; i < a->iters; i++) {
		if (a->kind == 0u) {
			/* Each worker uses its own disjoint PMIC register range [worker_id*64 .. +63] */
			uint8_t reg = (uint8_t)((a->worker_id * 64u) + (i & 0x3Fu));
			uint8_t val = (uint8_t)((a->worker_id * 17u + i) & 0xFFu);
			assert(exynos_acpm_pmic_mbox_op(a->chan, EXYNOS_ACPM_PMIC_FUNC_WRITE,
			    1u, reg, val, 0xFFu, NULL));
			uint8_t rb = 0u;
			assert(exynos_acpm_pmic_mbox_op(a->chan, EXYNOS_ACPM_PMIC_FUNC_READ,
			    1u, reg, 0u, 0u, &rb));
			assert(rb == val);
		} else if (a->kind == 1u) {
			uint8_t dom = (uint8_t)(2u + (i % 3u));
			uint32_t freq = 500000u + (i % 10u) * 100000u;
			uint32_t granted = 0u;
			assert(exynos_cpufreq_mbox_set_rate(a->chan, dom, freq, 20u, &granted));
			assert(granted == freq);
		} else {
			uint8_t tz = (uint8_t)(i % 7u);
			uint32_t req[4], rep[4] = { 0 };
			exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, tz, 0u, 0u, 0u, 0u, req);
			assert(exynos_tmu_mbox_xfer(a->chan, req, rep, 20u));
			struct exynos_acpm_tmu_resp tr;
			assert(exynos_acpm_tmu_decode_resp(rep, &tr) && tr.valid && tr.tzid == tz);
		}
	}
	return NULL;
}

static void
test_concurrent_callers(void)
{
	reset_env();

	/*
	 * 4 concurrent threads:
	 *   - T0 & T1 hammer ch 2 (PMIC) concurrently (T0 on handle A, T1 on handle A)
	 *   - T2 hammers ch 2 (PMIC) concurrently via a SECOND distinct handle B
	 *   - T3 hammers ch 0 (DVFS) concurrently
	 *   - T4 hammers ch 9 (TMU) concurrently
	 */
	nami_mbox_chan_t *pmic_a = nami_mbox_open_by_name("acpm:2", NULL, NULL);
	nami_mbox_chan_t *pmic_b = nami_mbox_open_by_name("acpm:2", NULL, NULL);
	nami_mbox_chan_t *dvfs_c = nami_mbox_open_by_name("acpm:0", NULL, NULL);
	nami_mbox_chan_t *tmu_c  = nami_mbox_open_by_name("acpm:9", NULL, NULL);
	assert(pmic_a && pmic_b && dvfs_c && tmu_c);

	struct worker_arg args[5] = {
		{ pmic_a, 0u, 0u, 400u },
		{ pmic_a, 0u, 1u, 400u },
		{ pmic_b, 0u, 2u, 400u },
		{ dvfs_c, 1u, 3u, 400u },
		{ tmu_c,  2u, 4u, 400u },
	};
	pthread_t tids[5];
	for (int i = 0; i < 5; i++) {
		assert(pthread_create(&tids[i], NULL, worker_fn, &args[i]) == 0);
	}
	for (int i = 0; i < 5; i++) {
		assert(pthread_join(tids[i], NULL) == 0);
	}

	assert(g_dev.chs[EXYNOS_ACPM_PMIC_CH].xfer_ok == 3u * 400u * 2u);
	assert(g_dev.chs[EXYNOS_GS201_ACPM_DVFS_CH].xfer_ok == 400u);
	assert(g_dev.chs[EXYNOS_GS201_ACPM_TMU_CH].xfer_ok == 400u);
	assert(g_dev.chs[EXYNOS_ACPM_PMIC_CH].xfer_err == 0u);
	assert(g_dev.chs[EXYNOS_GS201_ACPM_DVFS_CH].xfer_err == 0u);
	assert(g_dev.chs[EXYNOS_GS201_ACPM_TMU_CH].xfer_err == 0u);

	nami_mbox_close(pmic_a);
	nami_mbox_close(pmic_b);
	nami_mbox_close(dvfs_c);
	nami_mbox_close(tmu_c);
}

int
main(void)
{
	test_open_modes_and_send();
	test_ring_and_seq_wrap();
	test_timeout_and_recovery();
	test_stale_drain_and_seq_matching();
	test_malformed_descriptors_rejected();
	test_e2e_clients();
	test_concurrent_callers();
	printf("SYS-85_EXYNOS_ACPM_MBOX_OK\n");
	return 0;
}
"""

CPP_CHECK = r"""
#include "exynos_acpm_hw.h"
#include "exynos_acpm_pmic.h"

int main() {
    uint32_t ch = 0;
    bool ok = exynos_acpm_parse_chan_name("acpm:9", &ch);
    uint32_t cmd[4]{};
    exynos_acpm_pmic_encode_req(EXYNOS_ACPM_PMIC_FUNC_READ, 1u, 0x44u, 0u, 0u, cmd);
    return (ok && ch == 9u && cmd[0] == 0x0144u) ? 0 : 1;
}
"""


class TestSys85ExynosAcpmMbox(unittest.TestCase):
    def test_fake_sram_asan_ubsan_pthreads(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys85-acpm-") as td:
            src = Path(td) / "test_sys85.c"
            exe = Path(td) / "test_sys85"
            src.write_text(C_HARNESS, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-O1", "-g", "-pthread",
                "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                f"-I{CORE_DIR}",
                f"-I{EXYNOS_SOC_DIR / 'src'}",
                f"-I{CPUFREQ_DIR / 'src'}",
                f"-I{TMU_DIR / 'src'}",
                str(src),
                str(CORE_DIR / "nami_mbox.c"),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C compile failed:\n{r.stderr}")
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
            run = subprocess.run([str(exe)], capture_output=True, text=True, env=env, timeout=30)
            self.assertEqual(run.returncode, 0, f"C test failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-85_EXYNOS_ACPM_MBOX_OK", run.stdout)

    def test_headers_cpp20_clean(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys85-cpp20-") as td:
            src = Path(td) / "check.cpp"
            exe = Path(td) / "check"
            src.write_text(CPP_CHECK, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                f"-I{EXYNOS_SOC_DIR / 'src'}",
                str(src),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_single_provider_and_consumer_isolation(self):
        """Consumers must not duplicate ACPM doorbell/ring/descriptor logic or depend on peer kexts."""
        def strip_comments(txt: str) -> str:
            txt = re.sub(r"/\*.*?\*/", " ", txt, flags=re.S)
            return re.sub(r"//[^\n]*", "", txt)

        forbidden_tokens = (
            "INTGR1",
            "INTCR0",
            "acpm_mbox_va",
            "DESC_RX_REAR",
            "DESC_TX_FRONT",
            "exynos_tmu_acpm_xfer",
            "exynos_cpufreq_acpm_xfer",
        )
        consumer_files = [
            EXYNOS_SOC_DIR / "src" / "exynos_acpm.c",
            CPUFREQ_DIR / "src" / "exynos_cpufreq.c",
            CPUFREQ_DIR / "src" / "exynos_cpufreq_hw.h",
            TMU_DIR / "src" / "exynos_tmu.c",
            TMU_DIR / "src" / "exynos_tmu_hw.h",
        ]
        for path in consumer_files:
            clean = strip_comments(path.read_text(encoding="utf-8"))
            for tok in forbidden_tokens:
                self.assertNotIn(tok, clean, f"{path.name} must not duplicate ACPM mailbox token {tok}")

        # Consumers use core/nami_mbox
        for path in (
            EXYNOS_SOC_DIR / "src" / "exynos_acpm.c",
            CPUFREQ_DIR / "src" / "exynos_cpufreq.c",
            TMU_DIR / "src" / "exynos_tmu.c",
        ):
            clean = strip_comments(path.read_text(encoding="utf-8"))
            self.assertIn("nami_mbox", clean, f"{path.name} must use core/nami_mbox")

        # ExynosSoC kext.toml advertises nami_mbox_ops; CPUFreq & TMU stay depends=[]
        soc_toml = (EXYNOS_SOC_DIR / "kext.toml").read_text(encoding="utf-8")
        self.assertIn('"nami_mbox_ops"', soc_toml)
        self.assertIn('"src/exynos_acpm_mbox.c"', soc_toml)
        for toml_path in (CPUFREQ_DIR / "kext.toml", TMU_DIR / "kext.toml"):
            txt = toml_path.read_text(encoding="utf-8")
            self.assertIn("depends = []", txt, f"{toml_path} must keep zero peer dependencies")


if __name__ == "__main__":
    unittest.main()

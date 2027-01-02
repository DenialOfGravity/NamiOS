#!/usr/bin/env python3
"""Host unit tests for DSP-24 Step 4 / Milestone B Part 1 (ExynosDisplayDECON):
  1. C11 + ASan/UBSan tests of exynos_decon_hw.h:
     - 32-bit vs >4 GiB PA validation (0xfac00000 bypass OK; >4 GiB 0x880000000 /
       0x8c0000000 / 0xa0ec00000 rejected with ERANGE, never silently truncated;
       SysMMU 32-bit IOVA window 0x40000000..0x80000000 accepted when iommu_active).
     - 1440x3120 BGRA stride/alignment validation (5760 exact, 5888 padded 256B,
       misaligned/undersized rejected, RDMA_SRC_SIZE/RDMA_IMG_SIZE encoding).
     - nami_fb_hw_frame validation (nl==1 IOVA 1:1 BGRA, nl==0 bypass, rejections
       of legacy_pa under active IOMMU, multi-layer, UBWC, YUV, scaled/cropped).
     - Shadow update (GLOBAL|CMP|WINDOWS) + HW TE unmask flip state machine,
       TE-edge shadow latch verification, PENDING -> LATCHED -> LATE transitions.
     - Fallback behavior when DPP0 is absent/disabled (deconflip=0), and automatic
       degradation after 3 RDMA DMA errors or 3 consecutive missed shadow flips,
       plus fb restore (address + boot stride).
     - DECON0 frame_start/frame_done IRQ W1C handling & empty-IRQ storm guard.
  2. C++20 + ASan/UBSan header cleanliness check for exynos_decon_hw.h.
  3. Cheetah device.toml & ExynosDisplayDECON portable kext manifest checks.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
DECON_DIR = REPO / "kexts/soc/exynos/ExynosDisplayDECON"
DECON_SRC = DECON_DIR / "src"


def _cc() -> str:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    assert cc is not None, "host C compiler required"
    return cc


def _cxx() -> str:
    cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
    assert cxx is not None, "host C++ compiler required"
    return cxx


C_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_display.h"
#include "exynos_decon_hw.h"

struct fake_decon_dpp {
    uint32_t decon_fc;
    uint32_t decon_global_con;
    uint32_t decon_trig_con;
    uint32_t decon_shd_up;
    uint32_t decon_int_en;
    uint32_t decon_int_pend;
    uint32_t decon_of_level;

    uint32_t dpp_irq;
    uint32_t dpp_src_size;
    uint32_t dpp_img_size;
    uint32_t dpp_base_y8;
    uint32_t dpp_shadow_y8;

    uint32_t idle_countdown;
    uint32_t write_count;
};

static uint32_t
fake_decon_rd(void *ctx, uint32_t off)
{
    struct fake_decon_dpp *f = (struct fake_decon_dpp *)ctx;
    switch (off) {
    case EXYNOS_DECON_FRAME_COUNT: return f->decon_fc;
    case EXYNOS_DECON_GLOBAL_CON:  return f->decon_global_con;
    case EXYNOS_DECON_TRIG_CON:    return f->decon_trig_con;
    case EXYNOS_DECON_SHD_UP_REQ:  return f->decon_shd_up;
    case EXYNOS_DECON_INT_EN:      return f->decon_int_en;
    case EXYNOS_DECON_INT_PEND:    return f->decon_int_pend;
    case EXYNOS_DECON_OF_LEVEL:    return f->decon_of_level;
    default:                       return 0u;
    }
}

static void
fake_decon_wr(void *ctx, uint32_t off, uint32_t val)
{
    struct fake_decon_dpp *f = (struct fake_decon_dpp *)ctx;
    f->write_count++;
    switch (off) {
    case EXYNOS_DECON_TRIG_CON:   f->decon_trig_con = val; break;
    case EXYNOS_DECON_SHD_UP_REQ: f->decon_shd_up = val; break;
    case EXYNOS_DECON_INT_EN:     f->decon_int_en = val; break;
    case EXYNOS_DECON_INT_PEND:   f->decon_int_pend &= ~val; break; /* W1C */
    default: break;
    }
}

static uint32_t
fake_dpp_rd(void *ctx, uint32_t off)
{
    struct fake_decon_dpp *f = (struct fake_decon_dpp *)ctx;
    switch (off) {
    case EXYNOS_RDMA_IRQ:                                  return f->dpp_irq;
    case EXYNOS_RDMA_SRC_SIZE:                             return f->dpp_src_size;
    case EXYNOS_RDMA_IMG_SIZE:                             return f->dpp_img_size;
    case EXYNOS_RDMA_BASEADDR_Y8:                          return f->dpp_base_y8;
    case EXYNOS_RDMA_SHADOW_OFF + EXYNOS_RDMA_BASEADDR_Y8: return f->dpp_shadow_y8;
    default:                                               return 0u;
    }
}

static void
fake_dpp_wr(void *ctx, uint32_t off, uint32_t val)
{
    struct fake_decon_dpp *f = (struct fake_decon_dpp *)ctx;
    f->write_count++;
    switch (off) {
    case EXYNOS_RDMA_IRQ:         f->dpp_irq &= ~val; break; /* W1C */
    case EXYNOS_RDMA_SRC_SIZE:    f->dpp_src_size = val; break;
    case EXYNOS_RDMA_IMG_SIZE:    f->dpp_img_size = val; break;
    case EXYNOS_RDMA_BASEADDR_Y8: f->dpp_base_y8 = val; break;
    default: break;
    }
}

static void
fake_delay_us(void *ctx, uint32_t us)
{
    struct fake_decon_dpp *f = (struct fake_decon_dpp *)ctx;
    (void)us;
    if (f->idle_countdown > 0u) {
        if (--f->idle_countdown == 0u) {
            f->decon_global_con |= EXYNOS_DECON_IDLE_STATUS;
            f->decon_of_level = 0u;
        }
    }
}

static const struct exynos_decon_io_ops g_fake_io = {
    .decon_rd32 = fake_decon_rd,
    .decon_wr32 = fake_decon_wr,
    .dpp_rd32   = fake_dpp_rd,
    .dpp_wr32   = fake_dpp_wr,
    .delay_us   = fake_delay_us,
};

/* Simulate a panel TE edge: if unmasked & enabled, advance FC and latch shadow if requested. */
static void
sim_te_pulse(struct fake_decon_dpp *f, bool latch_shadow)
{
    if ((f->decon_trig_con & (EXYNOS_DECON_HW_TRIG_EN | EXYNOS_DECON_HW_TRIG_MASK)) !=
        EXYNOS_DECON_HW_TRIG_EN) {
        return;
    }
    f->decon_fc++;
    if (latch_shadow && (f->decon_shd_up & EXYNOS_DECON_SHD_UP_GLOBAL) != 0u) {
        if ((f->decon_shd_up & EXYNOS_DECON_SHD_UP_WIN0) != 0u) {
            f->dpp_shadow_y8 = f->dpp_base_y8;
        }
        f->decon_shd_up = 0u;
    }
}

static void
test_dma_addr_validation(void)
{
    uint32_t a32 = 0u;

    /* 1. Bypass mode (<4 GiB DRAM only, >= 0x80000000, 64B aligned). */
    assert(exynos_decon_validate_dma_addr(0xfac00000ULL, false, &a32) == 0);
    assert(a32 == 0xfac00000u);
    assert(exynos_decon_validate_dma_addr(0x80000000ULL, false, &a32) == 0);
    assert(a32 == 0x80000000u);
    assert(exynos_decon_validate_dma_addr(0x9c000040ULL, false, &a32) == 0);
    assert(a32 == 0x9c000040u);

    /* Reject >4 GiB 36-bit/40-bit PAs in bypass AND IOMMU (never truncate!). */
    assert(exynos_decon_validate_dma_addr(0x880000000ULL, false, &a32) == ERANGE);
    assert(exynos_decon_validate_dma_addr(0x8c0000000ULL, false, &a32) == ERANGE);
    assert(exynos_decon_validate_dma_addr(0xa0ec00000ULL, false, &a32) == ERANGE);
    assert(exynos_decon_validate_dma_addr(0x100000000ULL, false, &a32) == ERANGE);
    assert(exynos_decon_validate_dma_addr(0x8c0000000ULL, true, &a32) == ERANGE);
    assert(exynos_decon_validate_dma_addr(0x10000000000ULL, true, &a32) == ERANGE);

    /* Reject zero, misaligned, and MMIO/low addresses in bypass. */
    assert(exynos_decon_validate_dma_addr(0ULL, false, &a32) == EINVAL);
    assert(exynos_decon_validate_dma_addr(0xfac00020ULL, false, &a32) == EINVAL);
    assert(exynos_decon_validate_dma_addr(0x1c240000ULL, false, &a32) == EINVAL);
    assert(exynos_decon_validate_dma_addr(0x40000000ULL, false, &a32) == EINVAL);

    /* 2. SysMMU active mode (valid 32-bit IOVA in 0x01000000..0xF0000000). */
    assert(exynos_decon_validate_dma_addr(0x40000000ULL, true, &a32) == 0);
    assert(a32 == 0x40000000u);
    assert(exynos_decon_validate_dma_addr(0x80000000ULL, true, &a32) == 0);
    assert(a32 == 0x80000000u);
    assert(exynos_decon_validate_dma_addr(0x00800000ULL, true, &a32) == EINVAL);
    assert(exynos_decon_validate_dma_addr(0xfac00000ULL, true, &a32) == EINVAL);
}

static void
test_stride_and_frame_validation(void)
{
    uint32_t src_reg = 0u, img_reg = 0u;

    /* 1440x3120 BGRA: exact stride 5760 (90 * 64) and padded 256B stride 5888 (92 * 64). */
    assert(exynos_decon_validate_stride(1440u, 3120u, 5760u, &src_reg, &img_reg) == 0);
    assert(src_reg == ((3120u << 16) | 1440u));
    assert(img_reg == ((3120u << 16) | 1440u));

    assert(exynos_decon_validate_stride(1440u, 3120u, 5888u, &src_reg, &img_reg) == 0);
    assert(src_reg == ((3120u << 16) | 1472u));
    assert(img_reg == ((3120u << 16) | 1440u));

    /* Misaligned (not 64B), undersized, or out-of-range dimensions rejected. */
    assert(exynos_decon_validate_stride(1440u, 3120u, 5764u, NULL, NULL) == EINVAL);
    assert(exynos_decon_validate_stride(1440u, 3120u, 5696u, NULL, NULL) == EINVAL);
    assert(exynos_decon_validate_stride(100u, 3120u, 448u, NULL, NULL) == EINVAL);
    assert(exynos_decon_validate_stride(1440u, 5000u, 5760u, NULL, NULL) == EINVAL);

    /* Validate nl==1 SysMMU IOVA direct-scanout frame. */
    struct nami_fb_hw_frame fr;
    memset(&fr, 0, sizeof(fr));
    fr.nl = 1u;
    fr.ly[0].iova = 0x42000000u;
    fr.ly[0].surf_w = 1440u;
    fr.ly[0].surf_h = 3120u;
    fr.ly[0].bytes_per_row = 5760u;
    fr.ly[0].sx = 0u; fr.ly[0].sy = 0u; fr.ly[0].sw = 1440u; fr.ly[0].sh = 3120u;
    fr.ly[0].dx = 0u; fr.ly[0].dy = 0u; fr.ly[0].dw = 1440u; fr.ly[0].dh = 3120u;
    fr.ly[0].fmt_kind = NAMI_FB_LY_FMT_BGRA;

    uint32_t addr = 0u, stride = 0u;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, &addr, &stride) == 0);
    assert(addr == 0x42000000u && stride == 5760u);

    /* Reject UBWC, YUV, scaled rect, non-zero offset, multi-layer. */
    fr.ly[0].ubwc_live = 1u;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, NULL, NULL) == ENOTSUP);
    fr.ly[0].ubwc_live = 0u;

    fr.ly[0].fmt_kind = NAMI_FB_LY_FMT_NV12;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, NULL, NULL) == ENOTSUP);
    fr.ly[0].fmt_kind = NAMI_FB_LY_FMT_BGRA;

    fr.ly[0].sw = 1125u;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, NULL, NULL) == EINVAL);
    fr.ly[0].sw = 1440u;

    fr.ly[0].offset = 64u;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, NULL, NULL) == ENOTSUP);
    fr.ly[0].offset = 0u;

    fr.nl = 2u;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, NULL, NULL) == ENOTSUP);

    /* nl==0 legacy_pa accepted in bypass (<4 GiB) and rejected under active IOMMU. */
    memset(&fr, 0, sizeof(fr));
    fr.nl = 0u;
    fr.legacy_pa = 0xfac00000u;
    fr.legacy_w = 1440u;
    fr.legacy_h = 3120u;
    fr.legacy_stride = 5760u;
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, false, &addr, &stride) == 0);
    assert(addr == 0xfac00000u && stride == 5760u);
    assert(exynos_decon_validate_scanout_frame(&fr, 1440u, 3120u, true, NULL, NULL) == EINVAL);

    /* Verify DSP-24 slot length for 1440x3120 linear matches 0x1124000 (18 MiB page-aligned). */
    uint64_t slot_len = nami_display_calc_slot_len(1440u, 3120u, 1440u, 3120u, 64u, NAMI_DISP_MOD_LINEAR, false);
    assert(slot_len == 0x1124000ULL);
}

static void
test_flip_state_machine_and_latch(void)
{
    struct fake_decon_dpp fake;
    memset(&fake, 0, sizeof(fake));
    fake.decon_fc = 100u;
    fake.decon_global_con = 0x133u; /* IDLE_STATUS set */
    fake.decon_trig_con = 0x3070u;  /* bootloader masked */
    fake.dpp_src_size = (3120u << 16) | 1440u;
    fake.dpp_img_size = (3120u << 16) | 1440u;
    fake.dpp_base_y8 = 0x80000000u;
    fake.dpp_shadow_y8 = 0x80000000u;

    struct exynos_decon_flip_hw hw;
    memset(&hw, 0, sizeof(hw));
    hw.io = &g_fake_io;
    hw.io_ctx = &fake;
    hw.dpp_ready = true;
    hw.iommu_active = true;
    hw.panel_w = 1440u;
    hw.panel_h = 3120u;
    hw.boot_stride = 5760u;
    hw.cur_stride = 5760u;
    hw.boot_src_size = (3120u << 16) | 1440u;
    hw.fb_dma_addr = 0x80000000u;
    hw.active_addr = 0x80000000u;

    /* Arm flip to SysMMU slot 0 IOVA 0x40000000 with padded 256B stride 5888. */
    uint32_t fc0 = 0u;
    assert(exynos_decon_hw_arm_flip(&hw, 0x40000000u, 5888u, &fc0) == 0);
    assert(fc0 == 100u);
    assert(fake.dpp_base_y8 == 0x40000000u);
    assert(fake.dpp_src_size == ((3120u << 16) | 1472u));
    assert((fake.decon_shd_up & EXYNOS_DECON_SHD_UP_ALL) == EXYNOS_DECON_SHD_UP_ALL);
    assert(exynos_decon_hw_trig_active(&hw));
    assert(exynos_decon_hw_flip_state(&hw) == NAMI_DISPLAY_FLIP_PENDING);

    /* Before TE pulse: check_latch returns false. */
    uint32_t frames = 99u;
    bool clear = true;
    assert(!exynos_decon_hw_check_latch(&hw, fc0, false, &frames, &clear));
    assert(frames == 0u && !clear);

    /* Simulate TE pulse: shadow latches 0x40000000, SHD_UP clears, FC increments. */
    sim_te_pulse(&fake, true);
    assert(exynos_decon_hw_check_latch(&hw, fc0, false, &frames, &clear));
    assert(frames == 1u && clear);
    assert(hw.active_addr == 0x40000000u);
    assert(hw.flips_armed == 1u && hw.flips_verified == 1u && hw.flips_missed == 0u);
    assert(exynos_decon_hw_flip_state(&hw) == NAMI_DISPLAY_FLIP_LATCHED);

    /* Second flip to slot 1 IOVA 0x42000000, back to 5760 stride. */
    assert(exynos_decon_hw_arm_flip(&hw, 0x42000000u, 5760u, &fc0) == 0);
    assert(fake.dpp_src_size == ((3120u << 16) | 1440u));
    sim_te_pulse(&fake, true);
    assert(exynos_decon_hw_flip_state(&hw) == NAMI_DISPLAY_FLIP_LATCHED);
    assert(hw.active_addr == 0x42000000u && hw.flips_verified == 2u);

    /* Restore back to boot FB (scanout_leave). */
    exynos_decon_hw_restore_fb(&hw);
    assert(fake.dpp_base_y8 == 0x80000000u);
    assert((fake.decon_shd_up & EXYNOS_DECON_SHD_UP_ALL) == EXYNOS_DECON_SHD_UP_ALL);
}

static void
test_fallback_and_error_degradation(void)
{
    struct fake_decon_dpp fake;
    memset(&fake, 0, sizeof(fake));
    fake.decon_fc = 10u;
    fake.decon_global_con = 0x113u; /* busy */
    fake.decon_of_level = 128u;
    fake.idle_countdown = 3u;
    fake.decon_trig_con = EXYNOS_DECON_HW_TRIG_EN;
    fake.dpp_base_y8 = 0xfac00000u;
    fake.dpp_shadow_y8 = 0xfac00000u;

    struct exynos_decon_flip_hw hw;
    memset(&hw, 0, sizeof(hw));
    hw.io = &g_fake_io;
    hw.io_ctx = &fake;
    hw.panel_w = 1440u;
    hw.panel_h = 3120u;
    hw.boot_stride = 5760u;
    hw.cur_stride = 5760u;
    hw.boot_src_size = (3120u << 16) | 1440u;
    hw.fb_dma_addr = 0xfac00000u;

    /* 1. Wait idle transitions cleanly once countdown hits 0. */
    assert(exynos_decon_hw_wait_idle(&hw, 200u));
    assert((fake.decon_global_con & EXYNOS_DECON_IDLE_STATUS) != 0u);
    assert(fake.decon_of_level == 0u);

    /* 2. DPP absent / deconflip=0 fallback: arm_flip fails with ENODEV, check_latch never stalls. */
    hw.dpp_ready = false;
    assert(exynos_decon_hw_arm_flip(&hw, 0xfac00000u, 5760u, NULL) == ENODEV);
    assert(exynos_decon_hw_check_latch(&hw, 10u, false, NULL, NULL));
    assert(exynos_decon_hw_flip_state(&hw) == NAMI_DISPLAY_FLIP_LATCHED);

    /* 3. Missed shadow flips degrade cleanly after 3 consecutive misses. */
    hw.dpp_ready = true;
    for (uint32_t i = 0u; i < EXYNOS_DECON_MAX_MISSED_FLIPS; i++) {
        uint32_t fc0 = 0u;
        assert(!hw.degraded);
        assert(exynos_decon_hw_arm_flip(&hw, 0x9c000000u + i * 0x1000u, 5760u, &fc0) == 0);
        sim_te_pulse(&fake, false); /* shadow fails to follow */
        sim_te_pulse(&fake, false); /* 2 frames elapsed */
        uint32_t frames = 0u;
        bool clear = true;
        assert(exynos_decon_hw_check_latch(&hw, fc0, false, &frames, &clear));
        assert(frames == 2u && !clear);
    }
    assert(hw.degraded);
    assert(hw.flips_missed == 3u);
    assert(exynos_decon_hw_arm_flip(&hw, 0x9c000000u, 5760u, NULL) == ENODEV);

    /* 4. RDMA DMA errors degrade cleanly after 3 errors and W1C clears RDMA_IRQ. */
    hw.degraded = false;
    hw.dma_errors = 0u;
    hw.dma_error_mask = 0u;
    for (uint32_t i = 0u; i < EXYNOS_DECON_MAX_DMA_ERRORS; i++) {
        fake.dpp_irq = (1u << 21) | EXYNOS_RDMA_IRQ_FRAME_DONE;
        bool deg = exynos_decon_hw_poll_rdma_errors(&hw);
        assert((fake.dpp_irq & EXYNOS_RDMA_IRQ_ERRORS) == 0u);
        assert((fake.dpp_irq & EXYNOS_RDMA_IRQ_FRAME_DONE) != 0u); /* non-error bit preserved */
        assert(deg == (i + 1u >= EXYNOS_DECON_MAX_DMA_ERRORS));
    }
    assert(hw.degraded && hw.dma_errors == 3u && hw.dma_error_mask == (1u << 21));
}

static void
test_decon_vsync_irq_and_storm_guard(void)
{
    struct fake_decon_dpp fake;
    memset(&fake, 0, sizeof(fake));
    fake.decon_int_en = EXYNOS_DECON_INT_EN_GLOBAL | EXYNOS_DECON_INT_FRAME_START;
    fake.decon_int_pend = EXYNOS_DECON_INT_FRAME_START;

    struct exynos_decon_flip_hw hw;
    memset(&hw, 0, sizeof(hw));
    hw.io = &g_fake_io;
    hw.io_ctx = &fake;

    /* Normal frame_start IRQ returns FRAME_START and W1C-clears pending bit. */
    uint32_t ev = exynos_decon_hw_handle_irq(&hw);
    assert(ev == EXYNOS_DECON_IRQ_FRAME_START);
    assert(fake.decon_int_pend == 0u);
    assert(hw.irq_empty_run == 0u);

    /* Storm guard disables DECON_INT_EN_GLOBAL after EXYNOS_DECON_IRQ_STORM_LIMIT empty IRQs. */
    uint32_t storm = 0u;
    for (uint32_t i = 0u; i <= EXYNOS_DECON_IRQ_STORM_LIMIT; i++) {
        storm = exynos_decon_hw_handle_irq(&hw);
    }
    assert((storm & EXYNOS_DECON_IRQ_STORM) != 0u);
    assert((fake.decon_int_en & EXYNOS_DECON_INT_EN_GLOBAL) == 0u);
}

int main(void)
{
    test_dma_addr_validation();
    test_stride_and_frame_validation();
    test_flip_state_machine_and_latch();
    test_fallback_and_error_degradation();
    test_decon_vsync_irq_and_storm_guard();
    printf("DSP24_EXYNOS_DECON_FLIP_C_OK\n");
    return 0;
}
"""

CXX_HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>

#include "nami_display.h"
#include "exynos_decon_hw.h"

int main()
{
    uint32_t a32 = 0u;
    assert(exynos_decon_validate_dma_addr(0xfac00000ULL, false, &a32) == 0 && a32 == 0xfac00000u);
    assert(exynos_decon_validate_dma_addr(0x8c0000000ULL, false, &a32) == ERANGE);
    assert(exynos_decon_validate_dma_addr(0x40000000ULL, true, &a32) == 0 && a32 == 0x40000000u);

    uint32_t src_sz = 0u, img_sz = 0u;
    assert(exynos_decon_validate_stride(1440u, 3120u, 5760u, &src_sz, &img_sz) == 0);
    assert(src_sz == ((3120u << 16) | 1440u) && img_sz == src_sz);

    std::printf("DSP24_EXYNOS_DECON_FLIP_CXX_OK\n");
    return 0;
}
"""


class TestDsp24ExynosDeconFlip(unittest.TestCase):
    def test_c11_asan_ubsan_flip_state_machine(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dsp24-decon-c-") as td:
            p = Path(td)
            (p / "t.c").write_text(C_HARNESS, encoding="utf-8")
            exe = p / "t"
            subprocess.run(
                [
                    _cc(),
                    "-std=gnu11",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    f"-I{CORE_DIR}",
                    f"-I{DECON_SRC}",
                    str(p / "t.c"),
                    str(CORE_DIR / "nami_display.c"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("DSP24_EXYNOS_DECON_FLIP_C_OK", r.stdout)

    def test_cxx20_asan_ubsan_header_cleanliness(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dsp24-decon-cxx-") as td:
            p = Path(td)
            (p / "t.cpp").write_text(CXX_HARNESS, encoding="utf-8")
            exe = p / "t"
            subprocess.run(
                [
                    _cxx(),
                    "-std=c++20",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    f"-I{CORE_DIR}",
                    f"-I{DECON_SRC}",
                    str(p / "t.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("DSP24_EXYNOS_DECON_FLIP_CXX_OK", r.stdout)

    def test_cheetah_device_toml_and_portable_kext_manifest(self) -> None:
        dev = tomllib.loads((REPO / "devices/cheetah/device.toml").read_text(encoding="utf-8"))
        bdef = dev["boot"]["defaults"]
        self.assertEqual(bdef["sweetscanout"], "2")
        self.assertEqual(bdef["sweetscanslots"], "3")
        self.assertEqual(bdef["sweetmtl"], "1")
        self.assertEqual(bdef["sweetfbx"], "0xd")

        addrs = dev["soc"]["addrs"]
        self.assertEqual(addrs["decon0"], 0x1C240000)
        self.assertEqual(addrs["dpp0_dma"], 0x1C0B0000)
        self.assertEqual(addrs["sysmmu_dpu0"], 0x1C100000)
        self.assertEqual(addrs["klog_ll"], 0xFCC00000)
        self.assertEqual(addrs["gpu"], 0x28000000)
        self.assertEqual(dev["soc"]["irqs"]["decon0"], 273)

        km = tomllib.loads((DECON_DIR / "kext.toml").read_text(encoding="utf-8"))["kext"]
        self.assertEqual(km["class"], "portable")
        self.assertEqual(km["kpi_abi_version"], 2)
        self.assertEqual(km["depends"], [])

        src = (DECON_SRC / "exynos_decon.c").read_text(encoding="utf-8")
        for forbidden in ("SYSCTL_INT(", "SYSCTL_PROC(", "LCK_MTX_DECLARE(", "TUNABLE(", "ml_io_map("):
            self.assertNotIn(forbidden, src)


if __name__ == "__main__":
    unittest.main()

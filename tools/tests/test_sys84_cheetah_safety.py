#!/usr/bin/env python3
"""Host unit tests for SYS-84 (Pixel 7 Pro safety: shim UFS write policy,
Exynos cluster watchdog arming + kernel takeover, and cheetah klog_ll PA).

Exercises real production C code under ASan/UBSan (-O2 -Wall -Wextra -Werror):
  1. shim/ufs.c + shim/adt.c + shim/fdt.c with a simulated UFSHCI host & GPT disk:
     - Default-deny (cheetah, unknown, omitted, empty, "none", invalid) -> 0 MMIO, 0 UFS writes.
     - Read-only (SHIM_SHOWLOG mode) -> reads succeed, 0 SCSI WRITE(10).
     - Permitted device (redfin -> "userdata") -> writes only inside userdata tail + SYNC CACHE.
     - Custom partition ("namisave") -> writes only inside namisave, userdata untouched.
     - Compile-time -DSHIM_NO_UFS_WRITE -> 0 SCSI WRITE(10) even when policy allows.
  2. shim/exynos_wdt.h + kexts/soc/exynos/ExynosSoC/src/exynos_platform.c:
     - GS201 24.576 MHz & 26 MHz WTCON/WTDAT/WTCNT math + clamp edge cases.
     - Shim arm -> countdown -> kernel takeover (default wdt=-1 adopts & pets immediately).
     - Periodic pet reload, unarmed WDT1 untouched, and disable overrides (namiwdt=0, wdt=0, etc.).
  3. devices/cheetah/device.toml + tools/mkadt.py + nami_board_gen.h:
     - mkadt emits klog_ll=0xfcc00000 in /chosen/nami-board even under fdt_first=true.
     - 4 MiB klog_ll span has zero overlap with all cheetah memory & /reserved-memory regions.
"""
from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SHIM_DIR = REPO / "shim"
TOOLS_DIR = REPO / "tools"
EXYNOS_PLAT_SRC = REPO / "kexts/soc/exynos/ExynosSoC/src/exynos_platform.c"
CHEETAH_MERGED_DTS = Path("/mnt/d/cheetah-factory/extracted/dts/cheetah_mp_merged.dts")

sys.path.insert(0, str(TOOLS_DIR))
import adt  # noqa: E402
import mkadt  # noqa: E402


def _cc() -> str:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    assert cc is not None, "host C compiler required"
    return cc


def _build_chosen_fdt(props: dict[str, bytes]) -> bytes:
    """Build a minimal valid big-endian FDT with /chosen properties."""
    strings = bytearray()
    str_off: dict[str, int] = {}

    def s_off(name: str) -> int:
        if name not in str_off:
            str_off[name] = len(strings)
            strings.extend(name.encode("ascii") + b"\0")
        return str_off[name]

    def pad4(b: bytearray) -> None:
        while len(b) & 3:
            b.append(0)

    def emit_prop(buf: bytearray, k: str, v: bytes) -> None:
        buf.extend(struct.pack(">III", 3, len(v), s_off(k)))
        buf.extend(v)
        pad4(buf)

    dt = bytearray()
    dt.extend(struct.pack(">I", 1))
    dt.extend(b"\0")
    pad4(dt)
    emit_prop(dt, "#address-cells", struct.pack(">I", 2))
    emit_prop(dt, "#size-cells", struct.pack(">I", 2))
    dt.extend(struct.pack(">I", 1))
    dt.extend(b"chosen\0")
    pad4(dt)
    for pk, pv in props.items():
        emit_prop(dt, pk, pv)
    dt.extend(struct.pack(">I", 2))
    dt.extend(struct.pack(">I", 2))
    dt.extend(struct.pack(">I", 9))

    off_rsv = 40
    rsv = b"\0" * 16
    off_struct = off_rsv + len(rsv)
    off_strings = off_struct + len(dt)
    total = off_strings + len(strings)
    hdr = struct.pack(
        ">IIIIIIIIII",
        0xD00DFEED, total, off_struct, off_strings, off_rsv,
        17, 16, 0, len(strings), len(dt),
    )
    return hdr + rsv + bytes(dt) + bytes(strings)


UFS_HARNESS_C = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adt.h"
#include "fdt.h"
#include "log.h"
#include "ufs.h"
#include "util.h"

void log_printf(const char *fmt, ...) { (void)fmt; }
void vzero(void *p, unsigned long n) { memset(p, 0, n); }
void vcopy(void *dst, const void *src, unsigned long n) { memcpy(dst, src, n); }
void delay_ms(unsigned ms) { (void)ms; }
uint64_t ticks_now(void) { return 0; }
uint64_t ms_to_ticks(uint64_t ms) { return ms; }

/* Simulated 4 KiB-block UFS LUN 0 with GPT partitions:
 *   - userdata: LBA 100 .. 2099 (2000 blocks >= UFS_SCRATCH_TAIL + UFS_RESCUE_BLOCKS + 16 = 1169)
 *   - namisave: LBA 2100 .. 3599 (1500 blocks)
 */
#define SIM_BLOCKS   4096u
#define SIM_BLKSIZE  4096u
#define UD_FIRST     100u
#define UD_BLOCKS    2000u
#define NS_FIRST     2100u
#define NS_BLOCKS    1500u

static uint8_t sim_disk[SIM_BLOCKS][SIM_BLKSIZE];
static uint32_t sim_regs[0x100 / 4];
static uint32_t mmio_reads;
static uint32_t mmio_writes;
static uint32_t scsi_reads;
static uint32_t scsi_writes;
static uint32_t scsi_syncs;
static uint64_t last_write_lba;
static uint32_t last_write_cnt;

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)((v >> (8 * i)) & 0xffu);
}

static void set_gpt_entry(uint8_t *e, const char *name, uint64_t first, uint64_t last) {
    memset(e, 0, 128);
    e[0] = 0x11; /* non-zero type GUID */
    write_le64(e + 32, first);
    write_le64(e + 40, last);
    for (size_t i = 0; name[i] && i < 35; i++) {
        e[56 + 2 * i] = (uint8_t)name[i];
        e[57 + 2 * i] = 0;
    }
}

static void sim_reset(void) {
    memset(sim_disk, 0xA5, sizeof(sim_disk));
    /* LBA 1: GPT header */
    memset(sim_disk[1], 0, SIM_BLKSIZE);
    memcpy(sim_disk[1], "EFI PART", 8);
    write_le64(sim_disk[1] + 72, 2);   /* entry_lba = 2 */
    write_le32(sim_disk[1] + 80, 4);   /* nent = 4 */
    write_le32(sim_disk[1] + 84, 128); /* esz = 128 */
    /* LBA 2: GPT entries */
    memset(sim_disk[2], 0, SIM_BLKSIZE);
    set_gpt_entry(sim_disk[2] + 0 * 128, "boot_a", 34, 99);
    set_gpt_entry(sim_disk[2] + 1 * 128, "userdata", UD_FIRST, UD_FIRST + UD_BLOCKS - 1);
    set_gpt_entry(sim_disk[2] + 2 * 128, "namisave", NS_FIRST, NS_FIRST + NS_BLOCKS - 1);

    /* Seed known marker in userdata scratch block 0 for read-only verification. */
    memset(sim_disk[UD_FIRST + UD_BLOCKS - UFS_SCRATCH_TAIL], 0x5A, SIM_BLKSIZE);
    memcpy(sim_disk[UD_FIRST + UD_BLOCKS - UFS_SCRATCH_TAIL], "PREVSHIM", 8);

    memset(sim_regs, 0, sizeof(sim_regs));
    sim_regs[0x00 / 4] = (1u << 24) | 0x1fu; /* CAP: 64AS=1 */
    sim_regs[0x08 / 4] = 0x210u;             /* VER: 2.1 (Qcom) */
    sim_regs[0x30 / 4] = 0x0bu;              /* HCS: DP | UTRLRDY | UCRDY */
    sim_regs[0x34 / 4] = 0x01u;              /* HCE: enabled */

    mmio_reads = mmio_writes = 0;
    scsi_reads = scsi_writes = scsi_syncs = 0;
    last_write_lba = 0;
    last_write_cnt = 0;
}

static void sim_exec_doorbell(void) {
    uint64_t utrl_pa = ((uint64_t)sim_regs[0x54 / 4] << 32) | sim_regs[0x50 / 4];
    struct ufs_utrd *u = (struct ufs_utrd *)(uintptr_t)utrl_pa;
    uint64_t ucd_pa = ((uint64_t)u->ucdbau << 32) | u->ucdba;
    uint8_t *cmd = (uint8_t *)(uintptr_t)ucd_pa;
    uint8_t *resp = cmd + 512;
    struct ufs_prdt_entry *prdt = (struct ufs_prdt_entry *)(cmd + 1024);

    uint8_t op = cmd[16];
    uint32_t lba = ((uint32_t)cmd[18] << 24) | ((uint32_t)cmd[19] << 16) |
                   ((uint32_t)cmd[20] << 8) | cmd[21];
    uint32_t cnt = ((uint32_t)cmd[23] << 8) | cmd[24];
    uint64_t buf_pa = ((uint64_t)prdt[0].addr_hi << 32) | prdt[0].addr_lo;
    uint8_t *buf = (uint8_t *)(uintptr_t)buf_pa;

    memset(resp, 0, 512);
    resp[0] = 0x21; /* RESPONSE UPIU */
    u->dw2 = 0;     /* OCS = SUCCESS */

    if (op == 0x00) {
        /* TEST UNIT READY */
    } else if (op == 0x28) {
        scsi_reads++;
        assert(lba + cnt <= SIM_BLOCKS);
        memcpy(buf, sim_disk[lba], (size_t)cnt * SIM_BLKSIZE);
    } else if (op == 0x2a) {
        scsi_writes++;
        last_write_lba = lba;
        last_write_cnt = cnt;
        assert(lba + cnt <= SIM_BLOCKS);
        memcpy(sim_disk[lba], buf, (size_t)cnt * SIM_BLKSIZE);
    } else if (op == 0x35) {
        scsi_syncs++;
    } else {
        assert(0 && "unexpected SCSI opcode");
    }
    sim_regs[0x58 / 4] = 0; /* clear UTRLDBR */
}

uint32_t ufs_test_rd32(uintptr_t base, uint32_t off) {
    (void)base;
    mmio_reads++;
    assert(off < sizeof(sim_regs));
    return sim_regs[off / 4];
}

void ufs_test_wr32(uintptr_t base, uint32_t off, uint32_t v) {
    (void)base;
    mmio_writes++;
    assert(off < sizeof(sim_regs));
    if (off == 0x20) {
        sim_regs[off / 4] &= ~v;
        return;
    }
    sim_regs[off / 4] = v;
    if (off == 0x58 && (v & 1u)) {
        sim_exec_doorbell();
    }
}

static unsigned char *read_all(const char *path, uint32_t *out_sz) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    assert(sz > 0);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc((size_t)sz);
    assert(b != NULL);
    assert(fread(b, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *out_sz = (uint32_t)sz;
    return b;
}

int main(int argc, char **argv) {
    assert(argc == 5);
    /* argv[1]=cheetah.adt, argv[2]=redfin.adt, argv[3]=unknown.adt, argv[4]=probe.dtb */
    uint32_t c_sz = 0, r_sz = 0, u_sz = 0, f_sz = 0;
    unsigned char *c_adt = read_all(argv[1], &c_sz);
    unsigned char *r_adt = read_all(argv[2], &r_sz);
    unsigned char *u_adt = read_all(argv[3], &u_sz);
    unsigned char *p_dtb = read_all(argv[4], &f_sz);

    char raw[64], norm[UFS_PART_NAME_MAX];
    static uint8_t blk[SIM_BLKSIZE];
    memset(blk, 0x42, sizeof(blk));

    /* 1. Policy normalization invariants */
    assert(ufs_policy_normalize_part(NULL, norm, sizeof(norm)) == 0 && norm[0] == '\0');
    assert(ufs_policy_normalize_part("", norm, sizeof(norm)) == 0 && norm[0] == '\0');
    assert(ufs_policy_normalize_part("none", norm, sizeof(norm)) == 0 && norm[0] == '\0');
    assert(ufs_policy_normalize_part("NONE", norm, sizeof(norm)) == 0 && norm[0] == '\0');
    assert(ufs_policy_normalize_part("../abl", norm, sizeof(norm)) == 0 && norm[0] == '\0');
    assert(ufs_policy_normalize_part("user data", norm, sizeof(norm)) == 0 && norm[0] == '\0');
    assert(ufs_policy_normalize_part("userdata", norm, sizeof(norm)) == 1 && strcmp(norm, "userdata") == 0);
    assert(ufs_policy_normalize_part("nami_log-1", norm, sizeof(norm)) == 1 && strcmp(norm, "nami_log-1") == 0);

    /* 2. Cheetah ADT: shim-ufs-write-partition="" -> 0 MMIO, 0 writes */
    sim_reset();
    assert(adt_board_str((uintptr_t)c_adt, c_sz, "shim-ufs-write-partition", raw, sizeof(raw)) == 1);
    assert(raw[0] == '\0');
    assert(ufs_policy_normalize_part(raw, norm, sizeof(norm)) == 0);
    assert(ufs_init(0x14700000UL, raw, 1) == -1);
    assert(mmio_reads == 0 && mmio_writes == 0 && scsi_writes == 0);
    assert(ufs_write_is_allowed() == 0);
    assert(ufs_scratch_write(0, 1, blk) == -1);
    assert(ufs_rescue_write(0, 1, blk) == -1);
    assert(scsi_writes == 0);

    /* 3. Unknown device ADT (missing shim-ufs-write-partition) -> default-deny, 0 writes */
    sim_reset();
    assert(adt_board_str((uintptr_t)u_adt, u_sz, "shim-ufs-write-partition", raw, sizeof(raw)) == 0);
    assert(ufs_init(0x01d84000UL, NULL, 1) == -1);
    assert(mmio_reads == 0 && mmio_writes == 0 && scsi_writes == 0);
    assert(ufs_scratch_write(0, 1, blk) == -1);
    assert(ufs_rescue_write(0, 1, blk) == -1);
    assert(scsi_writes == 0);

    /* 4. Read-only mode (SHIM_SHOWLOG: allow_write=0) -> reads work, 0 writes */
    sim_reset();
    assert(ufs_init(0x01d84000UL, "userdata", 0) == 0);
    assert(ufs_write_is_allowed() == 0);
    uint8_t rbuf[SIM_BLKSIZE];
    assert(ufs_scratch_read(0, 1, rbuf) == 0);
    assert(memcmp(rbuf, "PREVSHIM", 8) == 0);
    assert(ufs_scratch_write(0, 1, blk) == -1);
    assert(ufs_rescue_write(0, 1, blk) == -1);
    assert(scsi_writes == 0 && scsi_syncs == 0);

    /* 5. Redfin ADT: shim-ufs-write-partition="userdata" */
    sim_reset();
    assert(adt_board_str((uintptr_t)r_adt, r_sz, "shim-ufs-write-partition", raw, sizeof(raw)) == 1);
    assert(strcmp(raw, "userdata") == 0);
    assert(ufs_init(0x01d84000UL, raw, 1) == 0);
#ifdef SHIM_NO_UFS_WRITE
    assert(ufs_write_is_allowed() == 0);
    assert(ufs_scratch_write(0, 1, blk) == -1);
    assert(ufs_rescue_write(0, 1, blk) == -1);
    assert(scsi_writes == 0 && scsi_syncs == 0);
    printf("UFS_NOWRITE_OK\n");
#else
    assert(ufs_write_is_allowed() == 1);
    memcpy(blk, "REDFINLG", 8);
    assert(ufs_scratch_write(0, 1, blk) == 0);
    assert(scsi_writes == 1 && scsi_syncs == 1);
    assert(last_write_lba == UD_FIRST + UD_BLOCKS - UFS_SCRATCH_TAIL && last_write_cnt == 1);
    assert(ufs_scratch_read(0, 1, rbuf) == 0);
    assert(memcmp(rbuf, "REDFINLG", 8) == 0);

    memcpy(blk, "SWEETRSC", 8);
    assert(ufs_rescue_write(0, 1, blk) == 0);
    assert(scsi_writes == 2 && scsi_syncs == 2);
    assert(last_write_lba == UD_FIRST + UD_BLOCKS - UFS_SCRATCH_TAIL - UFS_RESCUE_BLOCKS);
    /* Verify namisave stayed completely untouched */
    for (uint32_t b = NS_FIRST; b < NS_FIRST + NS_BLOCKS; b++) {
        assert(sim_disk[b][0] == 0xA5);
    }

    /* 6. Custom partition ("namisave"): writes ONLY inside namisave, userdata untouched */
    sim_reset();
    assert(ufs_init(0x01d84000UL, "namisave", 1) == 0);
    memcpy(blk, "CUSTOMPT", 8);
    assert(ufs_scratch_write(0, 1, blk) == 0);
    assert(last_write_lba == NS_FIRST + NS_BLOCKS - UFS_SCRATCH_TAIL);
    assert(memcmp(sim_disk[UD_FIRST + UD_BLOCKS - UFS_SCRATCH_TAIL], "PREVSHIM", 8) == 0);

    /* 7. FDT /chosen/bootargs probe-only parsing */
    char ba[256];
    assert(fdt_chosen_str((uintptr_t)p_dtb, "bootargs", ba, sizeof(ba)) == 1);
    assert(ufs_parse_bootarg_part(ba, "nami.shim_ufs_write", raw, sizeof(raw)) == 1);
    assert(strcmp(raw, "userdata") == 0);
    assert(ufs_parse_bootarg_part("console=null", "nami.shim_ufs_write", raw, sizeof(raw)) == 0);
    assert(ufs_parse_bootarg_part("nami.shim_ufs_write=userdata nami.shim_ufs_write=",
                                  "nami.shim_ufs_write", raw, sizeof(raw)) == 1);
    assert(raw[0] == '\0');
    assert(ufs_policy_normalize_part(raw, norm, sizeof(norm)) == 0);

    printf("UFS_POLICY_OK\n");
#endif

    free(c_adt);
    free(r_adt);
    free(u_adt);
    free(p_dtb);
    return 0;
}
"""

WDT_HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "exynos_wdt.h"
#include "exynos_platform.c"

int main(void) {
    /* 1. Shim WDT timeout math: GS201 24.576 MHz -> 750 Hz exact */
    uint32_t wtcon = 0, cnt = 0;
    exynos_wdt_calc_params(24576000ULL, 30u, &wtcon, &cnt);
    assert(wtcon == 0xff39u);
    assert((wtcon & EXYNOS_WTCON_ENABLE) != 0);
    assert((wtcon & EXYNOS_WTCON_RSTEN) != 0);
    assert((wtcon & EXYNOS_WTCON_INTEN) == 0);
    assert(exynos_wdt_prescaler_div(wtcon) == 256u);
    assert(exynos_wdt_clksel_div(wtcon) == 128u);
    assert(cnt == 22500u); /* 30 * 750 = 22500 = 0x57e4 */

    exynos_wdt_calc_params(24576000ULL, 20u, &wtcon, &cnt);
    assert(cnt == 15000u); /* 20 * 750 = 15000 = 0x3a98 */

    /* 26 MHz Exynos OSCCLK -> 793.457 Hz -> 30 s = 23804 */
    exynos_wdt_calc_params(26000000ULL, 30u, &wtcon, &cnt);
    assert(cnt == 23804u);

    /* Clamping edge cases: 0 s -> 1 s (never 0), 120 s -> 0xffff (never wraps), clk 0 -> 24.576 MHz */
    exynos_wdt_calc_params(24576000ULL, 0u, &wtcon, &cnt);
    assert(cnt == 750u);
    exynos_wdt_calc_params(24576000ULL, 120u, &wtcon, &cnt);
    assert(cnt == 0xffffu);
    exynos_wdt_calc_params(0ULL, 30u, &wtcon, &cnt);
    assert(cnt == 22500u);

    /* 2. Shim arming + kernel takeover (default wdt=-1 adopts & pets immediately) */
    uint32_t regs0[4] = { 0, 0, 0, 0 };
    uint32_t regs1[4] = { 0xff18u, 0, 0, 0 }; /* disabled (ENABLE=0, RSTEN=0) */

    exynos_wdt_arm_regs(regs0, 24576000ULL, 30u, &wtcon, &cnt);
    assert(regs0[EXYNOS_WTCON / 4u] == 0xff39u);
    assert(regs0[EXYNOS_WTDAT / 4u] == 22500u);
    assert(regs0[EXYNOS_WTCNT / 4u] == 22500u);
    assert(regs0[EXYNOS_WTCLRINT / 4u] == 1u);

    /* Simulate early-boot countdown from 22500 -> 18000 before kernel takeover */
    regs0[EXYNOS_WTCNT / 4u] = 18000u;
    regs0[EXYNOS_WTCLRINT / 4u] = 0u;

    /* Policy checks matching QcomSoC: device.toml wdt=-1 keeps HW WDT armed; explicit overrides disable */
    assert(exynos_wdt_should_keep_armed(false, 1, false, 1, false, 1, true, -1) == true);
    assert(exynos_wdt_should_keep_armed(false, 1, false, 1, false, 1, false, -1) == true);
    assert(exynos_wdt_should_keep_armed(true, 1, false, 1, false, 1, true, -1) == true);
    assert(exynos_wdt_should_keep_armed(true, 0, false, 1, false, 1, true, -1) == false);
    assert(exynos_wdt_should_keep_armed(true, -1, false, 1, false, 1, true, -1) == false);
    assert(exynos_wdt_should_keep_armed(false, 1, true, 0, false, 1, true, -1) == false);
    assert(exynos_wdt_should_keep_armed(false, 1, false, 1, true, 0, true, -1) == false);
    assert(exynos_wdt_should_keep_armed(false, 1, false, 1, false, 1, true, 0) == false);

    uint32_t reload0 = 0, cb0 = 0, ca0 = 0;
    assert(exynos_wdt_adopt_regs(regs0, true, &reload0, &cb0, &ca0) == true);
    assert(reload0 == 22500u);
    assert(cb0 == 0xff39u && ca0 == 0xff39u);
    assert(regs0[EXYNOS_WTCNT / 4u] == 22500u); /* immediate pet on takeover */
    assert(regs0[EXYNOS_WTCLRINT / 4u] == 1u);

    /* Unarmed WDT1 stays off and is not adopted */
    uint32_t reload1 = 0, cb1 = 0, ca1 = 0;
    assert(exynos_wdt_adopt_regs(regs1, true, &reload1, &cb1, &ca1) == false);
    assert((regs1[EXYNOS_WTCON / 4u] & EXYNOS_WTCON_ENABLE) == 0);

    /* 3. Periodic pet reload via exynos_wdt_pet_nosleep() */
    exynos_wdt_va[0] = regs0;
    exynos_wdt_reload[0] = reload0;
    exynos_wdt_va[1] = regs1;
    exynos_wdt_reload[1] = reload1;

    regs0[EXYNOS_WTCNT / 4u] = 19000u;
    regs0[EXYNOS_WTCLRINT / 4u] = 0u;
    assert(exynos_wdt_pet_nosleep() == true);
    assert(regs0[EXYNOS_WTCNT / 4u] == 22500u);
    assert(regs0[EXYNOS_WTCLRINT / 4u] == 1u);
    assert(regs1[EXYNOS_WTCNT / 4u] == 0u);

    /* 4. Disable override clears ENABLE | INTEN | RSTEN */
    regs0[EXYNOS_WTCON / 4u] = 0xff3du; /* ENABLE | INTEN | RSTEN */
    assert(exynos_wdt_adopt_regs(regs0, false, &reload0, &cb0, &ca0) == false);
    assert((ca0 & (EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_INTEN | EXYNOS_WTCON_RSTEN)) == 0);
    assert(exynos_wdt_prescaler_div(ca0) == 256u);
    assert(exynos_wdt_clksel_div(ca0) == 128u);
    assert(exynos_wdt_pet_nosleep() == false);

    /* 5. Shim disarm helper */
    exynos_wdt_arm_regs(regs0, 24576000ULL, 30u, NULL, NULL);
    assert((regs0[EXYNOS_WTCON / 4u] & (EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_RSTEN)) ==
           (EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_RSTEN));
    exynos_wdt_disarm_regs(regs0);
    assert((regs0[EXYNOS_WTCON / 4u] & (EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_INTEN | EXYNOS_WTCON_RSTEN)) == 0);

    printf("EXYNOS_WDT_OK\n");
    return 0;
}
"""


class TestSys84CheetahSafety(unittest.TestCase):
    def test_device_pack_ufs_write_policies(self) -> None:
        """redfin explicitly allows 'userdata'; all experimental packs & unknown default-deny."""
        for dev, expected in (
            ("redfin", b"userdata\0"),
            ("cheetah", b"\0"),
            ("barbet", b"\0"),
            ("bramble", b"\0"),
            ("flame", b"\0"),
            ("sunfish", b"\0"),
        ):
            root = mkadt.build(highmem=True, device=dev)
            mkadt.apply_nami_board(root, repo_dir=REPO, codename=dev)
            chosen = next(c for c in root.children if c.name == "chosen")
            board = next(c for c in chosen.children if c.name == "nami-board")
            self.assertEqual(board.prop("shim-ufs-write-partition"), expected, f"device={dev}")
            # Must pass validate_nami_board_node cleanly.
            dev_data = mkadt.load_device_toml(REPO, dev)
            req = mkadt.load_required_board_keys(REPO)
            mkadt.validate_nami_board_node(
                root,
                req,
                fdt_only=bool((dev_data.get("soc") or {}).get("fdt_first", False)),
                board_only_addrs=(dev_data.get("soc") or {}).get("board_only_addrs"),
                device_data=dev_data,
            )

        # Unknown / omitted [storage] defaults to empty (deny).
        minimal_dev = {
            "device": {"codename": "unknown1", "model": "Unknown Phone", "soc": "generic"},
            "boot": {"defaults": {}},
        }
        nb = mkadt.build_nami_board_node(minimal_dev, 1)
        self.assertEqual(nb.prop("shim-ufs-write-partition"), b"\0")

        # Invalid partition names are rejected at ADT build time.
        for bad in ("../abl", "user data", "boot;reboot", "a" * 36):
            bad_dev = {
                "device": {"codename": "bad", "model": "Bad", "soc": "generic"},
                "storage": {"shim_ufs_write_partition": bad},
                "boot": {"defaults": {}},
            }
            with self.assertRaises(ValueError, msg=f"bad={bad!r}"):
                mkadt.build_nami_board_node(bad_dev, 1)

    def test_shim_ufs_write_policy_runtime_and_compile_guard(self) -> None:
        """Compile real shim/ufs.c + adt.c + fdt.c under ASan/UBSan and verify default-deny & redfin writes."""
        with tempfile.TemporaryDirectory(prefix="sys84-ufs-") as td:
            p = Path(td)
            # Build cheetah, redfin, and unknown (missing shim-ufs-write-partition) ADTs.
            c_root = mkadt.build(highmem=True, device="cheetah")
            mkadt.apply_nami_board(c_root, repo_dir=REPO, codename="cheetah")
            (p / "cheetah.adt").write_bytes(adt.serialize(c_root))

            r_root = mkadt.build(highmem=True, device="redfin")
            mkadt.apply_nami_board(r_root, repo_dir=REPO, codename="redfin")
            (p / "redfin.adt").write_bytes(adt.serialize(r_root))

            u_root = mkadt.build(qemu=True, qemu_cpus=4)
            (p / "unknown.adt").write_bytes(adt.serialize(u_root))

            (p / "probe.dtb").write_bytes(_build_chosen_fdt({
                "bootargs": b"console=null nami.shim_ufs_write=userdata\0",
            }))
            (p / "harness.c").write_text(UFS_HARNESS_C, encoding="utf-8")

            base_cmd = [
                _cc(), "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-DHOST_TEST_UFS_MMIO",
                f"-I{SHIM_DIR}",
                str(p / "harness.c"),
                str(SHIM_DIR / "ufs.c"),
                str(SHIM_DIR / "adt.c"),
                str(SHIM_DIR / "fdt.c"),
            ]

            exe = p / "ufs_test"
            subprocess.run([*base_cmd, "-o", str(exe)], check=True)
            r = subprocess.run(
                [str(exe), str(p / "cheetah.adt"), str(p / "redfin.adt"),
                 str(p / "unknown.adt"), str(p / "probe.dtb")],
                check=True, capture_output=True, text=True,
            )
            self.assertIn("UFS_POLICY_OK", r.stdout)

            # Recompile with -DSHIM_NO_UFS_WRITE: must refuse writes even for redfin.
            exe_nw = p / "ufs_nowrite"
            subprocess.run([*base_cmd, "-DSHIM_NO_UFS_WRITE", "-o", str(exe_nw)], check=True)
            r_nw = subprocess.run(
                [str(exe_nw), str(p / "cheetah.adt"), str(p / "redfin.adt"),
                 str(p / "unknown.adt"), str(p / "probe.dtb")],
                check=True, capture_output=True, text=True,
            )
            self.assertIn("UFS_NOWRITE_OK", r_nw.stdout)

    def test_exynos_wdt_shim_arming_and_kernel_takeover(self) -> None:
        """Compile shim/exynos_wdt.h + exynos_platform.c under ASan/UBSan and verify WDT math/takeover/pet/disable."""
        shim_src = (SHIM_DIR / "shim.c").read_text(encoding="utf-8")
        wdt_arm_src = shim_src[shim_src.index("static void wdt_arm"):]
        self.assertIn("exynos_wdt_arm_regs", wdt_arm_src)
        self.assertIn("if (hw.wdt_base)", wdt_arm_src)
        self.assertLess(wdt_arm_src.index("if (hw.wdt_base)"), wdt_arm_src.index("if (hw.exynos_wdt0)"))

        with tempfile.TemporaryDirectory(prefix="sys84-wdt-") as td:
            p = Path(td)
            (p / "wdt_test.c").write_text(WDT_HARNESS_C, encoding="utf-8")
            exe = p / "wdt_test"
            subprocess.run(
                [
                    _cc(), "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    f"-I{SHIM_DIR}",
                    f"-I{EXYNOS_PLAT_SRC.parent}",
                    str(p / "wdt_test.c"),
                    "-o", str(exe),
                ],
                check=True,
            )
            r = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("EXYNOS_WDT_OK", r.stdout)

    def test_cheetah_klog_ll_adt_and_zero_overlap(self) -> None:
        """Verify cheetah klog_ll is emitted in /chosen/nami-board, resolves via nami_board_gen.h, and overlaps nothing."""
        dev = mkadt.load_device_toml(REPO, "cheetah")
        addrs = dev["soc"]["addrs"]
        self.assertIn("klog_ll", addrs)
        self.assertIn("klog_ll", dev["soc"]["board_only_addrs"])
        klog_ll = int(addrs["klog_ll"])
        klog_ll_size = 4 << 20  # 2 * SWEET_LL_SLOT (2 * 2 MiB) in core/nami_log.c
        klog_ll_end = klog_ll + klog_ll_size

        # 4 KiB / 16 KiB / 4 MiB alignment and inside cheetah low 2 GiB DRAM
        self.assertEqual(klog_ll & 0x3FFF, 0)
        self.assertGreaterEqual(klog_ll, 0x80000000)
        self.assertLessEqual(klog_ll_end, 0x100000000)

        # Verify mkadt emits klog_ll in /chosen/nami-board even under fdt_first=true
        root = mkadt.build(highmem=True, device="cheetah")
        mkadt.apply_nami_board(root, repo_dir=REPO, codename="cheetah")
        chosen = next(c for c in root.children if c.name == "chosen")
        board = next(c for c in chosen.children if c.name == "nami-board")
        raw_ll = board.prop("klog_ll")
        self.assertIsNotNone(raw_ll, "mkadt omitted klog_ll from cheetah /chosen/nami-board")
        self.assertEqual(len(raw_ll), 8)
        self.assertEqual(struct.unpack("<Q", raw_ll)[0], klog_ll)

        # Verify kernel key schema in nami_board_gen.h maps NAMI_PA_KLOG_LL -> "klog_ll"
        req = mkadt.load_required_board_keys(REPO)
        self.assertIn("klog_ll", req["addrs"])

        # Collect all known forbidden / reserved / XNU regions on cheetah
        mem = dev["memory"]
        disp = dev["display"]
        forbidden: list[tuple[int, int, str]] = [
            (0x80000000, 0x86000000, "ABL kernel window"),
            (0x86000000, 0x8A000000, "ABL ramdisk window"),
            (0x8A000000, 0x8A200000, "ABL DTB window"),
            (int(disp["early_fb_pa"]), int(disp["early_fb_pa"]) + int(disp["early_fb_size"]), "early_fb"),
            (int(addrs["ramoops"]), int(addrs["ramoops"]) + (4 << 20), "ramoops"),
            (int(addrs["aoc_mem"]), int(addrs["aoc_mem"]) + 0x3000000, "aoc_mem"),
            (int(addrs["usb_dma_pool"]), int(addrs["usb_dma_pool"]) + 0x400000, "usb_dma_pool"),
            (int(mem["high_phys_base"]), int(mem["high_phys_base"]) + int(mem["high_mem_size"]), "XNU high DRAM"),
            (int(mem["panic_log_pa"]), int(mem["panic_log_pa"]) + 0x80000, "panic_log_pa"),
        ]
        # Also add every fixed /reserved-memory reg from cheetah_mp_merged.dts (all depths) when available.
        if CHEETAH_MERGED_DTS.is_file():
            dts = CHEETAH_MERGED_DTS.read_text(encoding="utf-8", errors="replace")
            in_rsv = False
            depth = 0
            node_name = ""
            for line in dts.splitlines():
                s = line.strip()
                if not in_rsv:
                    if s.startswith("reserved-memory {"):
                        in_rsv = True
                        depth = 1
                    continue
                if "{" in s:
                    node_name = s.split("{")[0].strip()
                    depth += s.count("{")
                if s.startswith("reg ="):
                    nums = [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", s)]
                    if len(nums) == 3:
                        a, sz = (nums[0] << 32) | nums[1], nums[2]
                        if sz > 0:
                            forbidden.append((a, a + sz, f"dts:{node_name}"))
                    elif len(nums) == 4:
                        a, sz = (nums[0] << 32) | nums[1], (nums[2] << 32) | nums[3]
                        if sz > 0:
                            forbidden.append((a, a + sz, f"dts:{node_name}"))
                if "}" in s:
                    depth -= s.count("}")
                    if depth == 0:
                        break

        for lo, hi, label in forbidden:
            overlaps = (klog_ll < hi) and (klog_ll_end > lo)
            self.assertFalse(
                overlaps,
                f"klog_ll [{klog_ll:#x}, {klog_ll_end:#x}) overlaps {label} [{lo:#x}, {hi:#x})",
            )


if __name__ == "__main__":
    unittest.main(verbosity=2)

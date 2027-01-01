#!/usr/bin/env python3
"""Host unit tests for SYS-76:
  1. Shared freestanding FDT/ADT read-only parser primitives (`core/nami_dt_raw.h`),
     compiled in both standard and `NAMI_DT_RAW_VOLATILE=1` modes with ASan/UBSan:
     - Truncated/corrupt FDT headers & struct streams, integer-overflow lengths,
       nested nodes, FDT_NOP, BE 32/64/multi-cell decoding, ranges translation,
       phandle lookup, and single-pass root/PSCI caching in `core/nami_fdt.c`.
     - Truncated/corrupt ADT blobs, placeholder bit 31, unaligned +1/+2/+3 reads,
       little-endian u32/u64 decoding, nested path traversal (`nami_adt_find_path`),
       sibling subtree skipping, and depth limits.
  2. `shim/mmu.c` + `shim/loader_plan.h` MMU-on copy page-table builder, cache-line
     alignment/coverage math, and runtime `shim_mmu_copy` / `nami.boot.mmu_copy`
     boot-arg parsing:
     - Full software 16 KiB-granule ARM64 page-table walker verifying real tables
       built by `mmu_build_tables()` on Pixel 5 (36-bit L2-rooted), >64 GiB
       (40-bit L1-rooted), and NC-framebuffer + WB-split scenarios.
     - Zero XPU carve-out leakage and zero Device-MMIO corruption.
"""
from __future__ import annotations

import os
import shutil
import struct
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
CORE_DIR = REPO / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
SHIM_DIR = REPO / "shim"
TOOLS_DIR = REPO / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import adt  # noqa: E402
import mkadt  # noqa: E402


DT_RAW_TEST_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef TEST_VOLATILE
#define NAMI_DT_RAW_VOLATILE 1
#endif
#include "nami_dt_raw.h"
#ifndef TEST_VOLATILE
#include "nami_fdt.h"
#endif

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffU);
    p[1] = (uint8_t)((v >> 8) & 0xffU);
    p[2] = (uint8_t)((v >> 16) & 0xffU);
    p[3] = (uint8_t)((v >> 24) & 0xffU);
}

static void test_endian_and_cells(void) {
    /* Place test bytes at odd +1 offset to verify unaligned safety. */
    uint8_t buf[32];
    memset(buf, 0xaa, sizeof(buf));
    const uint8_t be_bytes[16] = {
        0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc,
        0xdd, 0xee, 0xff, 0x01,
    };
    memcpy(buf + 1, be_bytes, 16);
    assert(nami_dt_rd_be32(buf + 1) == 0x11223344U);
    assert(nami_dt_rd_be64(buf + 1) == 0x1122334455667788ULL);
    assert(nami_dt_rd_be_cells(buf + 1, 0) == 0ULL);
    assert(nami_dt_rd_be_cells(buf + 1, 1) == 0x11223344ULL);
    assert(nami_dt_rd_be_cells(buf + 1, 2) == 0x1122334455667788ULL);
    /* 3-cell and 4-cell take low 64 bits. */
    assert(nami_dt_rd_be_cells(buf + 1, 3) == 0x5566778899aabbccULL);
    assert(nami_dt_rd_be_cells(buf + 1, 4) == 0x99aabbccddeeff01ULL);

    const uint8_t le_bytes[8] = { 0x78, 0x56, 0x34, 0x12, 0xf0, 0xde, 0xbc, 0x9a };
    memcpy(buf + 3, le_bytes, 8);
    assert(nami_dt_rd_le32(buf + 3) == 0x12345678U);
    assert(nami_dt_rd_le64(buf + 3) == 0x9abcdef012345678ULL);

    uint32_t al = 0;
    assert(nami_dt_align4_checked(0, &al) && al == 0);
    assert(nami_dt_align4_checked(1, &al) && al == 4);
    assert(nami_dt_align4_checked(4, &al) && al == 4);
    assert(nami_dt_align4_checked(0xfffffffcU, &al) && al == 0xfffffffcU);
    assert(!nami_dt_align4_checked(0xfffffffdU, &al));
    assert(!nami_dt_align4_checked(0xffffffffU, &al));
}

static void test_string_and_ranges_primitives(void) {
    const uint8_t slist[] = "foo,bar\0qcom,sm7250\0tail"; /* last element intentionally missing NUL */
    uint32_t slen = (uint32_t)(sizeof(slist) - 1); /* exclude C trailing NUL */
    assert(nami_dt_strlist_index(slist, slen, "foo,bar", true) == 0);
    assert(nami_dt_strlist_index(slist, slen, "qcom,sm7250", true) == 1);
    assert(nami_dt_strlist_index(slist, slen, "tail", true) == -1);
    assert(nami_dt_strlist_index(slist, slen, "tail", false) == 2);
    assert(nami_dt_strlist_has_prefix(slist, slen, "qcom,", true));
    assert(!nami_dt_strlist_has_prefix(slist, slen, "tai", true));
    assert(nami_dt_strlist_has_prefix(slist, slen, "tai", false));
    assert(nami_dt_strlist_contains(slist, slen, "sm7250", true));

    /* 2-entry ranges: child_ac=1, parent_ac=2, child_sc=1 */
    uint8_t rbuf[32];
    /* entry 0: child 0x1000 -> parent 0x00000001_00000000, size 0x2000 */
    put_be32(rbuf + 0,  0x00001000U);
    put_be32(rbuf + 4,  0x00000001U);
    put_be32(rbuf + 8,  0x00000000U);
    put_be32(rbuf + 12, 0x00002000U);
    /* entry 1: child 0x8000 -> parent 0x00000002_00000000, size 0 (wildcard when allowed) */
    put_be32(rbuf + 16, 0x00008000U);
    put_be32(rbuf + 20, 0x00000002U);
    put_be32(rbuf + 24, 0x00000000U);
    put_be32(rbuf + 28, 0x00000000U);

    uint64_t out = 0;
    assert(nami_fdt_raw_translate_range(rbuf, 32, 1, 2, 1, 0x1500ULL, false, &out));
    assert(out == 0x100000500ULL);
    assert(!nami_fdt_raw_translate_range(rbuf, 32, 1, 2, 1, 0x3000ULL, false, &out));
    /* Zero-size entry rejected in strict mode, accepted in wildcard mode */
    assert(!nami_fdt_raw_translate_range(rbuf, 32, 1, 2, 1, 0x8123ULL, false, &out));
    assert(nami_fdt_raw_translate_range(rbuf, 32, 1, 2, 1, 0x8123ULL, true, &out));
    assert(out == 0x200000123ULL);
}

static size_t build_sample_fdt(uint8_t *buf, size_t cap, bool use_hvc) {
    memset(buf, 0, cap);
    size_t s = 64;
    size_t str_base = 1024;
    size_t str_off = 0;

    #define EMIT32(v) do { put_be32(buf + s, (uint32_t)(v)); s += 4; } while (0)
    #define ADDSTR(name, out_off) do { \
        (out_off) = (uint32_t)str_off; \
        size_t _n = strlen(name) + 1; \
        memcpy(buf + str_base + str_off, (name), _n); \
        str_off += _n; \
    } while (0)
    #define BEGIN(name) do { \
        EMIT32(NAMI_FDT_BEGIN_NODE); \
        size_t _n = strlen(name) + 1; \
        memcpy(buf + s, (name), _n); \
        s = (s + _n + 3U) & ~3U; \
    } while (0)
    #define PROP_BYTES(name, ptr, len) do { \
        uint32_t _no; ADDSTR(name, _no); \
        EMIT32(NAMI_FDT_PROP); EMIT32(len); EMIT32(_no); \
        if ((len) > 0) { memcpy(buf + s, (ptr), (len)); s = (s + (len) + 3U) & ~3U; } \
    } while (0)
    #define PROP_U32(name, val) do { \
        uint8_t _b[4]; put_be32(_b, (val)); \
        PROP_BYTES(name, _b, 4); \
    } while (0)

    BEGIN("");
    const char *mdl = "SYS76 Test Phone";
    PROP_BYTES("model", mdl, strlen(mdl) + 1);
    const char compat[] = "sys76,phone\0arm,virt";
    PROP_BYTES("compatible", compat, sizeof(compat));
    PROP_U32("#address-cells", 2);
    PROP_U32("#size-cells", 2);
    EMIT32(NAMI_FDT_NOP);

    BEGIN("psci");
    const char *m = use_hvc ? "hvc" : "smc";
    PROP_BYTES("method", m, strlen(m) + 1);
    EMIT32(NAMI_FDT_END_NODE);

    BEGIN("bus@10000000");
    PROP_U32("#address-cells", 1);
    PROP_U32("#size-cells", 1);
    uint8_t r[16];
    put_be32(r + 0, 0x0);
    put_be32(r + 4, 0x0);
    put_be32(r + 8, 0x10000000U);
    put_be32(r + 12, 0x01000000U);
    PROP_BYTES("ranges", r, 16);

    BEGIN("child@2000");
    PROP_U32("phandle", 42);
    uint8_t reg[8];
    put_be32(reg + 0, 0x2000U);
    put_be32(reg + 4, 0x1000U);
    PROP_BYTES("reg", reg, 8);
    EMIT32(NAMI_FDT_END_NODE);

    BEGIN("legacy-ph@3000");
    PROP_U32("linux,phandle", 77);
    EMIT32(NAMI_FDT_END_NODE);

    EMIT32(NAMI_FDT_END_NODE); /* bus */
    EMIT32(NAMI_FDT_END_NODE); /* root */
    EMIT32(NAMI_FDT_END);

    uint32_t st_sz = (uint32_t)(s - 64);
    uint32_t tot = (uint32_t)(str_base + str_off);
    put_be32(buf + 0, NAMI_FDT_MAGIC);
    put_be32(buf + 4, tot);
    put_be32(buf + 8, 64);
    put_be32(buf + 12, (uint32_t)str_base);
    put_be32(buf + 16, 40);
    put_be32(buf + 20, 17);
    put_be32(buf + 24, 16);
    put_be32(buf + 28, 0);
    put_be32(buf + 32, (uint32_t)str_off);
    put_be32(buf + 36, st_sz);
    return tot;
}

static void test_fdt_raw_edge_cases(void) {
    uint8_t fdt[2048];
    size_t tot = build_sample_fdt(fdt, sizeof(fdt), true);

    struct nami_fdt_raw_hdr h;
    assert(nami_fdt_raw_parse_hdr(fdt, tot, NAMI_FDT_RAW_STRICT_VERSION | NAMI_FDT_RAW_REQUIRE_ALIGN4, &h));
    assert(h.totalsize == tot);

    /* Truncated max_len at every single byte below tot must fail cleanly. */
    for (size_t cut = 0; cut < tot; cut++) {
        assert(!nami_fdt_raw_parse_hdr(fdt, cut, NAMI_FDT_RAW_STRICT_VERSION, &h));
    }

    /* Unaligned base rejected when NAMI_FDT_RAW_REQUIRE_ALIGN4 is set, accepted without it. */
    uint8_t unal[2064];
    memcpy(unal + 1, fdt, tot);
    assert(!nami_fdt_raw_parse_hdr(unal + 1, tot, NAMI_FDT_RAW_REQUIRE_ALIGN4, &h));
    assert(nami_fdt_raw_parse_hdr(unal + 1, tot, NAMI_FDT_RAW_STRICT_VERSION, &h));

    /* Corrupt prop length = 0xffffffff must fail without integer overflow. */
    uint8_t bad_prop[2048];
    memcpy(bad_prop, fdt, tot);
    assert(nami_fdt_raw_parse_hdr(bad_prop, tot, NAMI_FDT_RAW_STRICT_VERSION, &h));
    /* Root starts at off 0: tok(4) + ""(4) = 8 -> first FDT_PROP tok at 8, len at 12. */
    put_be32(bad_prop + h.off_struct + 12, 0xffffffffU);
    struct nami_fdt_raw_prop pr;
    uint32_t next = 0;
    assert(!nami_fdt_raw_read_prop(&h, 12, &pr, &next));

    /* Unterminated string in strings block must return NULL from nami_fdt_raw_string_at. */
    uint8_t bad_str[2048];
    memcpy(bad_str, fdt, tot);
    memset(bad_str + h.off_strings, 'X', h.size_strings);
    assert(nami_fdt_raw_parse_hdr(bad_str, tot, NAMI_FDT_RAW_STRICT_VERSION, &h));
    assert(nami_fdt_raw_string_at(&h, 0) == NULL);

#ifndef TEST_VOLATILE
    /* Exercise core/nami_fdt.c single-pass init, phandle, ranges, and fuzz truncation. */
    assert(nami_fdt_init_blob(fdt, tot));
    assert(strcmp(nami_fdt_model(), "SYS76 Test Phone") == 0);
    assert(strcmp(nami_fdt_compatible(), "sys76,phone") == 0);
    assert(nami_fdt_psci_is_hvc() == true);

    nami_fdt_node_t ch = nami_fdt_find_phandle(42);
    assert(ch != NAMI_FDT_NODE_INVALID);
    uint64_t pa = 0, sz = 0;
    assert(nami_fdt_get_reg(ch, 0, &pa, &sz));
    assert(pa == 0x10002000ULL && sz == 0x1000ULL);
    assert(nami_fdt_find_phandle(77) != NAMI_FDT_NODE_INVALID);
    assert(nami_fdt_find_phandle(0) == NAMI_FDT_NODE_INVALID);
    assert(nami_fdt_find_phandle(0xffffffffU) == NAMI_FDT_NODE_INVALID);

    /* Non-HVC PSCI must reset g_fdt_psci_hvc to false. */
    size_t tot_smc = build_sample_fdt(fdt, sizeof(fdt), false);
    assert(nami_fdt_init_blob(fdt, tot_smc));
    assert(nami_fdt_psci_is_hvc() == false);

    /* Truncated struct block (missing FDT_END) must fail closed. */
    uint8_t trunc[2048];
    memcpy(trunc, fdt, tot_smc);
    put_be32(trunc + 36, h.size_struct - 4); /* chop FDT_END */
    assert(!nami_fdt_init_blob(trunc, tot_smc));
    assert(!nami_fdt_available());
#endif
}

static void test_adt_raw_edge_cases(const char *adt_path) {
    FILE *f = fopen(adt_path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    assert(fsz > 8);
    uint32_t sz = (uint32_t)fsz;
    uint8_t *raw = (uint8_t *)malloc(sz + 8);
    assert(raw != NULL);
    assert(fread(raw, 1, sz, f) == sz);
    fclose(f);

    /* Test at offsets +0, +1, +2, +3 for strict unaligned safety. */
    uint8_t *buf = (uint8_t *)malloc(sz + 16);
    assert(buf != NULL);
    for (uint32_t off = 0; off < 4; off++) {
        memcpy(buf + off, raw, sz);
        const uint8_t *a = buf + off;

        struct nami_adt_node_loc loc;
        assert(nami_adt_find_path(a, sz, "/chosen/nami-board", &loc));

        char codename[32] = {0};
        uint32_t plen = 0;
        assert(nami_adt_read_prop(a, sz, &loc, "codename", codename, sizeof(codename), &plen));
        assert(strcmp(codename, "qemu-virt") == 0);

        struct nami_adt_node_loc cpu0;
        assert(nami_adt_find_path(a, sz, "/cpus/cpu0", &cpu0));
        uint8_t reg4[4] = {0};
        assert(nami_adt_read_prop(a, sz, &cpu0, "reg", reg4, sizeof(reg4), &plen));
        assert(plen == 4 && nami_dt_rd_le32(reg4) == 0U);

        assert(!nami_adt_find_path(a, sz, "/chosen/does-not-exist", &loc));
        assert(!nami_adt_find_path(a, sz, "relative/path", &loc));

        /* Truncated ADT buffers must fail closed without OOB reads. */
        for (uint32_t cut = 0; cut < 64 && cut < sz; cut++) {
            (void)nami_adt_find_path(a, cut, "/chosen/nami-board", &loc);
        }
    }

    /* Synthetic ADT with placeholder bit 31 set and overflow prop size test. */
    uint8_t syn[128];
    memset(syn, 0, sizeof(syn));
    put_le32(syn + 0, 2); /* nprops */
    put_le32(syn + 4, 0); /* nchildren */
    memcpy(syn + 8, "name", 5);
    put_le32(syn + 8 + 32, 5);
    memcpy(syn + 8 + 36, "root", 5); /* padded to 8 -> next at 8+36+8 = 52 */
    memcpy(syn + 52, "phprop", 7);
    put_le32(syn + 52 + 32, NAMI_ADT_PLACEHOLDER | 4U);
    put_le32(syn + 52 + 36, 0xdeadbeefU);
    uint32_t syn_sz = 52 + 36 + 4;

    struct nami_adt_node_loc rloc;
    assert(nami_adt_find_path(syn, syn_sz, "/", &rloc));
    struct nami_adt_prop_view pv;
    assert(nami_adt_find_prop(syn, syn_sz, &rloc, "phprop", &pv));
    assert(pv.placeholder == true && pv.val_len == 4U);
    assert(nami_dt_rd_le32(syn + pv.val_off) == 0xdeadbeefU);

    /* Corrupt prop size = 0x7fffffff (would overflow align4 if unchecked). */
    put_le32(syn + 52 + 32, 0x7fffffffU);
    assert(!nami_adt_find_path(syn, syn_sz, "/", &rloc));

    free(buf);
    free(raw);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    test_endian_and_cells();
    test_string_and_ranges_primitives();
    test_fdt_raw_edge_cases();
    test_adt_raw_edge_cases(argv[1]);
    printf("DT_RAW_TESTS_OK\n");
    return 0;
}
"""


MMU_TEST_C = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmu.h"
#include "loader_plan.h"

#define ATTR_DEV 0U
#define ATTR_WB  1U
#define ATTR_NC  2U
#define D_TYPE_MASK 3ULL
#define D_BLOCK 1ULL
#define D_TABLE 3ULL
#define D_PAGE  3ULL
#define D_OA_MASK 0x0000ffffffffc000ULL
#define D_PXN (1ULL << 53)
#define D_UXN (1ULL << 54)

struct walk_res {
    int valid;
    int level;     /* 2 = 32M block, 3 = 16K page */
    uint64_t pa;
    uint32_t attr; /* MAIR index 0=DEV, 1=WB, 2=NC */
    int pxn;
    int uxn;
};

/* Software 16 KiB-granule ARM64 stage-1 page-table walker matching shim/mmu.c. */
static struct walk_res sw_walk_16k(const uint64_t *root, uint32_t t0sz, uint64_t va) {
    struct walk_res r = {0};
    const uint64_t *l2 = NULL;
    if (t0sz == 28U) {
        if (va >= (1ULL << 36)) return r;
        l2 = root;
    } else {
        uint64_t va_bits = 64U - t0sz;
        if (va >= (1ULL << va_bits)) return r;
        uint64_t l1_idx = (va >> MMU_L1_SHIFT) & (MMU_NENT - 1U);
        uint64_t d1 = root[l1_idx];
        if ((d1 & D_TYPE_MASK) != D_TABLE) return r;
        l2 = (const uint64_t *)(uintptr_t)(d1 & D_OA_MASK);
    }

    uint64_t l2_idx = (va >> MMU_BLK_SHIFT) & (MMU_NENT - 1U);
    uint64_t d2 = l2[l2_idx];
    if ((d2 & D_TYPE_MASK) == D_BLOCK) {
        r.valid = 1;
        r.level = 2;
        r.pa = (d2 & ~((MMU_BLK_SIZE - 1ULL)) & D_OA_MASK) | (va & (MMU_BLK_SIZE - 1ULL));
        r.attr = (uint32_t)((d2 >> 2) & 7U);
        r.pxn = (d2 & D_PXN) ? 1 : 0;
        r.uxn = (d2 & D_UXN) ? 1 : 0;
        return r;
    }
    if ((d2 & D_TYPE_MASK) != D_TABLE) return r;

    const uint64_t *l3 = (const uint64_t *)(uintptr_t)(d2 & D_OA_MASK);
    uint64_t l3_idx = (va >> MMU_PG_SHIFT) & (MMU_NENT - 1U);
    uint64_t d3 = l3[l3_idx];
    if ((d3 & D_TYPE_MASK) != D_PAGE) return r;

    r.valid = 1;
    r.level = 3;
    r.pa = (d3 & D_OA_MASK) | (va & (MMU_PG_SIZE - 1ULL));
    r.attr = (uint32_t)((d3 >> 2) & 7U);
    r.pxn = (d3 & D_PXN) ? 1 : 0;
    r.uxn = (d3 & D_UXN) ? 1 : 0;
    return r;
}

static void assert_map(const uint64_t *root, uint32_t t0sz, uint64_t pa,
                       uint32_t want_attr, int want_pxn, int want_level) {
    struct walk_res r = sw_walk_16k(root, t0sz, pa);
    assert(r.valid == 1);
    assert(r.pa == pa);
    assert(r.attr == want_attr);
    assert(r.pxn == want_pxn);
    assert(r.uxn == 1);
    if (want_level != 0)
        assert(r.level == want_level);
}

static void test_cache_and_clip_math(void) {
    /* CTR_EL0.DminLine [19:16]: 3 -> 32B, 4 -> 64B, 5 -> 128B, 0 -> 4B */
    assert(mmu_dcache_line_size(0ULL) == 4ULL);
    assert(mmu_dcache_line_size(3ULL << 16) == 32ULL);
    assert(mmu_dcache_line_size(4ULL << 16) == 64ULL);
    assert(mmu_dcache_line_size(5ULL << 16) == 128ULL);
    assert(mmu_dcache_line_size(15ULL << 16) == 4096ULL); /* clamped */

    uint64_t lo = 0, hi = 0;
    /* Single byte inside 64B line -> covers 1 line */
    assert(mmu_align_cache_range(0x1005ULL, 0x1006ULL, 64ULL, &lo, &hi) == 1ULL);
    assert(lo == 0x1000ULL && hi == 0x1040ULL);
    /* Exact 2-line boundary */
    assert(mmu_align_cache_range(0x1000ULL, 0x1080ULL, 64ULL, &lo, &hi) == 2ULL);
    assert(lo == 0x1000ULL && hi == 0x1080ULL);
    /* Straddling 3 lines */
    assert(mmu_align_cache_range(0x103fULL, 0x1081ULL, 64ULL, &lo, &hi) == 3ULL);
    assert(lo == 0x1000ULL && hi == 0x10c0ULL);
    /* Empty / invalid line sizes rejected */
    assert(mmu_align_cache_range(0x1000ULL, 0x1000ULL, 64ULL, &lo, &hi) == 0ULL);
    assert(mmu_align_cache_range(0x1000ULL, 0x2000ULL, 0ULL, &lo, &hi) == 0ULL);
    assert(mmu_align_cache_range(0x1000ULL, 0x2000ULL, 48ULL, &lo, &hi) == 0ULL);

    /* Inward 16 KiB clipping for untrusted boundary ranges */
    assert(mmu_clip_wb_range(0x84700013ULL, 0x86700013ULL, &lo, &hi) == 1);
    assert(lo == 0x84704000ULL && hi == 0x86700000ULL);
    assert(lo >= 0x84700013ULL && hi <= 0x86700013ULL);
    /* Exact 16 KiB aligned preserved 100% */
    assert(mmu_clip_wb_range(0x100000000ULL, 0x103500000ULL, &lo, &hi) == 1);
    assert(lo == 0x100000000ULL && hi == 0x103500000ULL);
    /* Sub-16 KiB or straddling-without-full-page range clipped to empty */
    assert(mmu_clip_wb_range(0x80001000ULL, 0x80007000ULL, &lo, &hi) == 0);
    assert(mmu_clip_wb_range(0x80000000ULL, 0x80003fffULL, &lo, &hi) == 0);
}

static void test_pixel5_l2_tables_and_xpu_isolation(void) {
    uint64_t *pool = (uint64_t *)aligned_alloc(MMU_PG_SIZE, MMU_POOL_PAGES * MMU_PG_SIZE);
    assert(pool != NULL);

    /* SM7250: TGran16=1, PARange=2 (40-bit), max DRAM = 0x280000000 (10 GiB <= 64 GiB -> T0SZ=28 L2-rooted) */
    uint64_t mmfr0 = (1ULL << 20) | 2ULL;
    uint64_t img_lo = 0xa7e80000ULL;
    uint64_t img_hi = 0xa7f90000ULL;
    struct mmu_wb_range wb[3] = {
        /* Unaligned initrd sharing 32M block with venus_fw@86a00000 */
        { 0x84700013ULL, 0x86700013ULL },
        /* Kernel + ADT + FDT + shimlog destination (53 MiB: 1 full 32M block + 21M boundary) */
        { 0x100000000ULL, 0x103500000ULL },
        /* Live DTB (670 KiB) */
        { 0xae280000ULL, 0xae328000ULL },
    };
    struct mmu_info info;
    memset(&info, 0, sizeof(info));

    int rc = mmu_build_tables(pool, MMU_POOL_PAGES, mmfr0, img_lo, img_hi,
                              0, 0, wb, 3, 0x280000000ULL, &info);
    assert(rc == 0);
    assert(info.t0sz == 28U && info.pa_bits == 36U && info.n_l2 == 1 && info.n_wb == 3);
    /* Expect 5 L3 tables: rd start(0x84M), rd end(0x86M), dst end(0x102M), dtb(0xaeM), img(0xa6M) */
    assert(info.n_l3 == 5);

    /* 1. Shim image is WB executable (PXN=0) at L3; pages right outside stay DEV! */
    assert_map(pool, info.t0sz, img_lo, ATTR_WB, 0, 3);
    assert_map(pool, info.t0sz, img_hi - 0x4000ULL, ATTR_WB, 0, 3);
    assert_map(pool, info.t0sz, img_lo - 0x4000ULL, ATTR_DEV, 1, 3);
    assert_map(pool, info.t0sz, img_hi, ATTR_DEV, 1, 3);

    /* 2. Unaligned initrd interior [0x84704000, 0x86700000) is WB PXN=1; head/tail & XPU stay DEV! */
    assert_map(pool, info.t0sz, 0x84700000ULL, ATTR_DEV, 1, 3); /* unaligned head page */
    assert_map(pool, info.t0sz, 0x84704000ULL, ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0x866fc000ULL, ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0x86700000ULL, ATTR_DEV, 1, 3); /* unaligned tail page */
    assert_map(pool, info.t0sz, 0x86a00000ULL, ATTR_DEV, 1, 3); /* venus_fw XPU in SAME 32M block! */
    assert_map(pool, info.t0sz, 0x80000000ULL, ATTR_DEV, 1, 2); /* hyp_region XPU */
    assert_map(pool, info.t0sz, 0x80900000ULL, ATTR_DEV, 1, 2); /* smem */
    assert_map(pool, info.t0sz, 0x8c000000ULL, ATTR_DEV, 1, 2); /* mpss XPU */

    /* 3. Kernel destination: interior 32M block uses compact L2 D_BLOCK; boundary uses L3! */
    assert_map(pool, info.t0sz, 0x100000000ULL, ATTR_WB,  1, 2);
    assert_map(pool, info.t0sz, 0x101ffc000ULL, ATTR_WB,  1, 2);
    assert_map(pool, info.t0sz, 0x102000000ULL, ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0x1034fc000ULL, ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0x103500000ULL, ATTR_DEV, 1, 3);

    /* 4. Live DTB interior is WB PXN=1; adjacent page stays DEV */
    assert_map(pool, info.t0sz, 0xae280000ULL, ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0xae324000ULL, ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0xae328000ULL, ATTR_DEV, 1, 3);

    /* 5. All Qualcomm & QEMU MMIO blocks stay strictly Device-nGnRnE (PXN=1)! */
    assert_map(pool, info.t0sz, 0x01d84000ULL, ATTR_DEV, 1, 2); /* UFS */
    assert_map(pool, info.t0sz, 0x09000000ULL, ATTR_DEV, 1, 2); /* PL011 */
    assert_map(pool, info.t0sz, 0x0ae00000ULL, ATTR_DEV, 1, 2); /* MDSS */
    assert_map(pool, info.t0sz, 0x0c440000ULL, ATTR_DEV, 1, 2); /* SPMI */
    assert_map(pool, info.t0sz, 0x17a00000ULL, ATTR_DEV, 1, 2); /* GICD */

    free(pool);
}

static void test_high_pa_l1_and_nc_split(void) {
    uint64_t *pool = (uint64_t *)aligned_alloc(MMU_PG_SIZE, MMU_POOL_PAGES * MMU_PG_SIZE);
    assert(pool != NULL);

    /* 40-bit PARange (2) with >64 GiB DRAM at 0x10_0000_0000 (L1-rooted, T0SZ=24) */
    uint64_t mmfr0 = (1ULL << 20) | 2ULL;
    uint64_t img_lo = 0x80080000ULL;
    uint64_t img_hi = 0x80180000ULL;
    /* Framebuffer at 0xa0000000 (32M NC block), plus a small WB range inside that same 32M block */
    struct mmu_wb_range wb[2] = {
        { 0x1000000000ULL, 0x1003000000ULL }, /* 48 MiB above 64 GiB! */
        { 0xa1000000ULL,   0xa1040000ULL   }, /* inside FB's 32M block to test old_attrs=NC preservation */
    };
    struct mmu_info info;
    memset(&info, 0, sizeof(info));

    int rc = mmu_build_tables(pool, MMU_POOL_PAGES, mmfr0, img_lo, img_hi,
                              0xa0000000ULL, 0x02000000ULL, wb, 2, 0x1100000000ULL, &info);
    assert(rc == 0);
    assert(info.t0sz == 24U && info.pa_bits == 40U && info.n_l2 >= 2);

    assert_map(pool, info.t0sz, 0x1000000000ULL, ATTR_WB,  1, 2); /* full 32M interior above 64G */
    assert_map(pool, info.t0sz, 0x1002ffc000ULL, ATTR_WB,  1, 3); /* boundary L3 above 64G */
    assert_map(pool, info.t0sz, 0x1003000000ULL, ATTR_DEV, 1, 3);
    /* FB block split preserved NC outside the WB sub-range! */
    assert_map(pool, info.t0sz, 0xa0000000ULL,   ATTR_NC,  1, 3);
    assert_map(pool, info.t0sz, 0xa1000000ULL,   ATTR_WB,  1, 3);
    assert_map(pool, info.t0sz, 0xa1040000ULL,   ATTR_NC,  1, 3);
    /* Low MMIO stays DEV */
    assert_map(pool, info.t0sz, 0x10400000ULL,   ATTR_DEV, 1, 2);

    /* Failure modes */
    assert(mmu_build_tables(pool, MMU_POOL_PAGES, 0ULL, img_lo, img_hi, 0, 0, NULL, 0, 0, &info) == -2);
    assert(mmu_build_tables(pool, MMU_POOL_PAGES, (1ULL << 20) | 1ULL, img_lo, img_hi,
                            0, 0, NULL, 0, 128ULL << 30, &info) == -3);
    assert(mmu_build_tables(pool, 1, mmfr0, img_lo, img_hi, 0, 0, NULL, 0, 0, &info) == -1);

    free(pool);
}

static void test_cmdline_bool_toggle(void) {
    assert(loader_cmdline_bool("debug=12 serial=1", 64, "shim_mmu_copy", 1) == 1);
    assert(loader_cmdline_bool("debug=12 shim_mmu_copy=0 serial=1", 64, "shim_mmu_copy", 1) == 0);
    assert(loader_cmdline_bool("shim_mmu_copy=1", 64, "shim_mmu_copy", 0) == 1);
    /* Last occurrence wins */
    assert(loader_cmdline_bool("shim_mmu_copy=0 foo=1 shim_mmu_copy=1", 64, "shim_mmu_copy", 0) == 1);
    assert(loader_cmdline_bool("nami.boot.mmu_copy=0", 64, "nami.boot.mmu_copy", 1) == 0);
    /* Substrings and invalid values ignored */
    assert(loader_cmdline_bool("xshim_mmu_copy=0 shim_mmu_copy=10 shim_mmu_copy=2", 64, "shim_mmu_copy", 1) == 1);
    assert(loader_cmdline_bool(NULL, 64, "shim_mmu_copy", 1) == 1);
}

int main(void) {
    test_cache_and_clip_math();
    test_pixel5_l2_tables_and_xpu_isolation();
    test_high_pa_l1_and_nc_split();
    test_cmdline_bool_toggle();
    printf("MMU_TESTS_OK\n");
    return 0;
}
"""


class TestSYS76DtAndMmu(unittest.TestCase):
    def _cc(self) -> str:
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "C compiler required")
        return cc  # type: ignore[return-value]

    def test_shared_dt_raw_normal_and_volatile(self) -> None:
        cc = self._cc()
        with tempfile.TemporaryDirectory(prefix="sys76-dtraw-") as td:
            tmp = Path(td)
            adt_path = tmp / "qemu.adt"
            adt_path.write_bytes(adt.serialize(mkadt.build(qemu=True, qemu_cpus=4)))
            src = tmp / "dt_raw_test.c"
            src.write_text(DT_RAW_TEST_C, encoding="utf-8")

            # 1. Standard mode (linked with core/nami_fdt.c)
            exe1 = tmp / "dt_raw_std"
            r = subprocess.run(
                [
                    cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-I", str(CORE_DIR),
                    str(src),
                    str(CORE_DIR / "nami_fdt.c"),
                    "-o", str(exe1),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, f"std compile failed:\n{r.stderr}")
            r1 = subprocess.run([str(exe1), str(adt_path)], capture_output=True, text=True, check=False)
            self.assertEqual(r1.returncode, 0, f"std run failed:\n{r1.stdout}\n{r1.stderr}")
            self.assertIn("DT_RAW_TESTS_OK", r1.stdout)

            # 2. Volatile Device-memory mode (as used by shim/fdt.c & shim/adt.c)
            exe2 = tmp / "dt_raw_vol"
            r = subprocess.run(
                [
                    cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-DTEST_VOLATILE=1",
                    "-I", str(CORE_DIR),
                    str(src),
                    "-o", str(exe2),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, f"volatile compile failed:\n{r.stderr}")
            r2 = subprocess.run([str(exe2), str(adt_path)], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"volatile run failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("DT_RAW_TESTS_OK", r2.stdout)

    def test_shim_mmu_page_tables_cache_and_cmdline_toggle(self) -> None:
        cc = self._cc()
        with tempfile.TemporaryDirectory(prefix="sys76-mmu-") as td:
            tmp = Path(td)
            src = tmp / "mmu_test.c"
            exe = tmp / "mmu_test"
            src.write_text(MMU_TEST_C, encoding="utf-8")
            r = subprocess.run(
                [
                    cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    "-DHOST_TEST",
                    "-I", str(SHIM_DIR),
                    str(src),
                    str(SHIM_DIR / "mmu.c"),
                    "-o", str(exe),
                ],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(r.returncode, 0, f"mmu compile failed:\n{r.stderr}")
            r2 = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, f"mmu run failed:\n{r2.stdout}\n{r2.stderr}")
            self.assertIn("MMU_TESTS_OK", r2.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)

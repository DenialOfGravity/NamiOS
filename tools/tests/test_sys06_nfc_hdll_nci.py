#!/usr/bin/env python3
"""Host unit tests for SYS-06: NamiNFCST54J HDLL download framing, NCI persona, and PowerToggle.

Compiles the real kernel driver `xnu/src/bsd/dev/nami/periph/nami_periph_nfc.c` inside a host
C harness (with AddressSanitizer + UBSan when supported) and tests:
  1. HDLL download framing: 0xa2 READ, 0xc0 WRITE up to 1028 B (10-bit len + chunk bit), 0xa7,
     0xf1 GET_VERSION, 0xf2 GET_SESSION_STATE, 0xe0 CHECK_INTEGRITY, 0xf0 RESET, CRC16.
  2. NXP 2F 14 GetTransitionValue reply length (`4F 14 07 00 01 04 <4B>`) preventing the
     `out_len - 1` underflow in iOS 27.3 libPN548_API `_NFDriverApplyRFConfig`.
  3. NXP 2F 2B SetRfCalData mirror + 2F 14 readback (up to 8 entries + session reset).
  4. `CFG_N = 32` CORE_SET_CONFIG / CORE_GET_CONFIG mirror for both standard (<0xa000) and
     NXP extended (0xA0xx) parameter IDs.
  5. RF_SET_LISTEN_MODE_ROUTING (21 01) / RF_GET_LISTEN_MODE_ROUTING (21 02) echo (including
     110 B payloads, CRC16 mode, and CORE_RESET reset-config vs keep-config clearing).
  6. AppleStockholmControlUserClient selector 13 PowerToggle (VEN low -> delay -> high, clamping,
     CRC clear, loader-latch refusal).
  7. Hybrid reader PBF segmentation (`nfc_reader=5` vs `nfc_reader=1` RF_BUSLEN on >8 B APDU).
  8. NamiNFCST54J KPI ABI v2 portable kext invariants.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NFC_C = ROOT / "xnu/src/bsd/dev/nami/periph/nami_periph_nfc.c"
KEXT_TOML = ROOT / "kexts/periph/nfc/NamiNFCST54J/kext.toml"


def crc16_ccitt_false(data: bytes) -> int:
    c = 0xFFFF
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if (c & 0x8000) else (c << 1) & 0xFFFF
    return c


def hdll_frame(payload: bytes, chunk: bool = False) -> bytes:
    n = len(payload)
    assert n <= 1023
    hdr = bytes([((n >> 8) & 0x03) | (0x04 if chunk else 0x00), n & 0xFF])
    body = hdr + payload
    crc = crc16_ccitt_false(body)
    return body + bytes([crc >> 8, crc & 0xFF])


def split_nci_packets(buf: bytes, with_crc: bool = False) -> list[bytes]:
    pkts = []
    i = 0
    while i < len(buf):
        assert i + 3 <= len(buf), f"truncated NCI header at {i}: {buf.hex()}"
        plen = 3 + buf[i + 2]
        step = plen + (2 if with_crc else 0)
        assert i + step <= len(buf), f"truncated NCI pkt at {i}: need {step}, have {len(buf) - i}"
        pkt = buf[i : i + plen]
        if with_crc:
            got_crc = (buf[i + plen] << 8) | buf[i + plen + 1]
            want_crc = crc16_ccitt_false(pkt)
            assert got_crc == want_crc, f"bad NCI CRC16: got {got_crc:#06x} want {want_crc:#06x}"
        pkts.append(pkt)
        i += step
    return pkts


STUB_HEADERS: dict[str, str] = {
    "kern/clock.h": """
#pragma once
#include <stdint.h>
#define NSEC_PER_MSEC 1000000ULL
static inline uint64_t mach_absolute_time(void) { return 1000000ULL; }
static inline void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = a; }
static inline void clock_interval_to_deadline(uint32_t i, uint32_t s, uint64_t *r) { *r = (uint64_t)i * s; }
""",
    "kern/thread.h": """
#pragma once
#include <stdint.h>
typedef void *thread_t;
typedef int wait_result_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
static inline thread_t current_thread(void) { return (thread_t)1; }
static inline int thread_block(thread_continue_t c) { (void)c; return 0; }
""",
    "kern/sched_prim.h": "#pragma once\n",
    "kern/thread_call.h": """
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef void *thread_call_t;
typedef void *thread_call_param_t;
typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);
static inline thread_call_t thread_call_allocate(thread_call_func_t f, thread_call_param_t p) { (void)f; (void)p; return (thread_call_t)1; }
static inline bool thread_call_cancel(thread_call_t c) { (void)c; return false; }
static inline bool thread_call_enter1_delayed(thread_call_t c, thread_call_param_t p, uint64_t d) { (void)c; (void)p; (void)d; return false; }
""",
    "kern/task.h": """
#pragma once
typedef void *task_t;
static inline task_t current_task(void) { return (task_t)1; }
""",
    "libkern/libkern.h": """
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#ifndef __unused
#define __unused __attribute__((unused))
#endif
static inline size_t stub_strlcpy(char *dst, const char *src, size_t size) {
    size_t slen = strlen(src);
    if (size > 0) {
        size_t copy = slen >= size ? size - 1 : slen;
        memcpy(dst, src, copy);
        dst[copy] = '\\0';
    }
    return slen;
}
#define strlcpy stub_strlcpy
""",
    "mach/mach_types.h": """
#pragma once
#include <stdint.h>
typedef int kern_return_t;
typedef uint64_t mach_vm_offset_t;
typedef uint64_t user_addr_t;
#define KERN_SUCCESS 0
""",
    "pexpert/pexpert.h": """
#pragma once
#include <stdbool.h>
static inline bool PE_parse_boot_argn(const char *name, void *buf, int len) { (void)name; (void)buf; (void)len; return false; }
""",
    "pexpert/arm64/nami_board.h": "#pragma once\n",
    "sys/errno.h": "#pragma once\n#include <errno.h>\n",
    "sys/systm.h": """
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
static inline int copyin(uint64_t u, void *k, size_t l) { (void)u; (void)k; (void)l; return EFAULT; }
static inline int copyout(const void *k, uint64_t u, size_t l) { (void)k; (void)u; (void)l; return EFAULT; }
""",
    "sys/sysctl.h": """
#pragma once
#include <stddef.h>
#include <stdint.h>
struct sysctl_oid { int dummy; };
struct sysctl_req { void *oldptr; size_t oldlen; void *newptr; size_t newlen; };
#define SYSCTL_HANDLER_ARGS (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
static inline int SYSCTL_OUT(struct sysctl_req *req, const void *p, size_t l) { (void)req; (void)p; (void)l; return 0; }
static inline int SYSCTL_IN(struct sysctl_req *req, void *p, size_t l) { (void)req; (void)p; (void)l; return 0; }
""",
    "sys/proc.h": """
#pragma once
#include <string.h>
static inline void proc_selfname(char *buf, int size) {
    const char *n = "nfcd";
    if (size > 0) { strncpy(buf, n, (size_t)size - 1); buf[size - 1] = '\\0'; }
}
static inline int proc_selfpid(void) { return 718; }
""",
    "sys/kern_control.h": """
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/kpi_mbuf.h>
typedef int errno_t;
typedef uint32_t u_int32_t;
typedef void *kern_ctl_ref;
struct sockaddr_ctl { uint32_t sc_unit; };
#define CTL_FLAG_REG_SOCK_STREAM 0x10
struct kern_ctl_reg {
    char ctl_name[96];
    uint32_t ctl_id;
    uint32_t ctl_flags;
    uint32_t ctl_sendsize;
    uint32_t ctl_recvsize;
    errno_t (*ctl_connect)(kern_ctl_ref, struct sockaddr_ctl *, void **);
    errno_t (*ctl_disconnect)(kern_ctl_ref, u_int32_t, void *);
    errno_t (*ctl_send)(kern_ctl_ref, u_int32_t, void *, mbuf_t, int);
    errno_t (*ctl_setopt)(kern_ctl_ref, u_int32_t, void *, int, void *, size_t);
    errno_t (*ctl_getopt)(kern_ctl_ref, u_int32_t, void *, int, void *, size_t *);
};
errno_t ctl_register(struct kern_ctl_reg *reg, kern_ctl_ref *ref);
errno_t ctl_deregister(kern_ctl_ref ref);
errno_t ctl_enqueuedata(kern_ctl_ref ref, u_int32_t unit, void *data, size_t len, uint32_t flags);
""",
    "sys/kpi_mbuf.h": """
#pragma once
#include <stddef.h>
struct stub_mbuf { const void *data; size_t len; struct stub_mbuf *next; };
typedef struct stub_mbuf *mbuf_t;
static inline void *mbuf_data(mbuf_t m) { return (void *)m->data; }
static inline size_t mbuf_len(mbuf_t m) { return m->len; }
static inline mbuf_t mbuf_next(mbuf_t m) { return m->next; }
static inline void mbuf_freem(mbuf_t m) { (void)m; }
""",
    "nami_runtime.h": """
#pragma once
#include <stdbool.h>
#define NAMI_NUB_NFC_PUBLISH 1
static inline int nami_nub_ctl(int op, bool on, const char *why) { (void)op; (void)on; (void)why; return 0; }
""",
    "nami_bus.h": """
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct nami_i2c_bus nami_i2c_bus_t;
typedef struct nami_gpio_ctrl nami_gpio_ctrl_t;
typedef bool (*nami_i2c_tx_filter_t)(const uint8_t *tx, unsigned nt);
struct nami_gpio_info { uint64_t reg_pa; uint32_t raw_cfg; uint32_t raw_io; bool is_output; unsigned in_val; unsigned out_val; };
#define NAMI_GPIO_DIR_OUT 1u
#define NAMI_GPIO_OUT_HIGH 2u
#define NAMI_GPIO_OUT_LOW 0u
#define NAMI_GPIO_PULL_NONE 0u
#define NAMI_GPIO_PULL_UP 1u
nami_i2c_bus_t *nami_i2c_open_by_fdt_pa(uint64_t pa, uint32_t khz, uint32_t flags);
int nami_i2c_set_tx_filter(nami_i2c_bus_t *b, uint8_t addr, nami_i2c_tx_filter_t fn);
int nami_i2c_require_tx_filter(uint64_t pa, uint8_t addr, nami_i2c_tx_filter_t fn);
bool nami_i2c_ready(nami_i2c_bus_t *b);
int nami_i2c_write_read(nami_i2c_bus_t *b, uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr);
nami_gpio_ctrl_t *nami_gpio_find_by_phandle(uint32_t ph);
nami_gpio_ctrl_t *nami_gpio_find_by_pa(uint64_t pa);
nami_gpio_ctrl_t *nami_gpio_default(void);
bool nami_gpio_ctrl_pin_ready(nami_gpio_ctrl_t *c, unsigned pin);
int nami_gpio_ctrl_get_info(nami_gpio_ctrl_t *c, unsigned pin, struct nami_gpio_info *out);
int nami_gpio_ctrl_read(nami_gpio_ctrl_t *c, unsigned pin);
int nami_gpio_ctrl_config(nami_gpio_ctrl_t *c, unsigned pin, uint32_t dir, uint32_t pull, uint32_t ma, uint32_t fn);
""",
    "nami_fdt.h": """
#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef int nami_fdt_node_t;
#define NAMI_FDT_NODE_INVALID (-1)
bool nami_fdt_available(void);
nami_fdt_node_t nami_fdt_next_node(nami_fdt_node_t cur, const char *name);
bool nami_fdt_node_enabled(nami_fdt_node_t n);
bool nami_fdt_node_is_compatible(nami_fdt_node_t n, const char *compat);
nami_fdt_node_t nami_fdt_parent(nami_fdt_node_t n);
bool nami_fdt_get_reg(nami_fdt_node_t n, unsigned idx, uint64_t *pa, uint64_t *sz);
bool nami_fdt_get_u32(nami_fdt_node_t n, const char *prop, uint32_t *out);
bool nami_fdt_get_u32_index(nami_fdt_node_t n, const char *prop, unsigned idx, uint32_t *out);
bool nami_fdt_get_gpio(nami_fdt_node_t n, const char *prop, unsigned idx, nami_fdt_node_t *ctrl, uint32_t *pin, uint32_t *flags);
""",
    "nami_kpi.h": """
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <mach/mach_types.h>
#include <sys/sysctl.h>
#include <kern/task.h>
typedef struct nami_kpi_mtx *nami_kpi_mtx_t;
typedef struct sysctl_oid *nami_sysctl_oid_t;
typedef int (*nami_sysctl_handler_t)(struct sysctl_oid *, void *, int, struct sysctl_req *);
#define NAMI_SYSCTL_RD 1u
#define NAMI_SYSCTL_RW 2u
nami_kpi_mtx_t nami_kpi_mtx_alloc(const char *name);
void nami_kpi_mtx_lock(nami_kpi_mtx_t m);
void nami_kpi_mtx_unlock(nami_kpi_mtx_t m);
void nami_kpi_sleep_ms(uint32_t ms);
int nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue, size_t valueSize, void *pValue, int *changed);
nami_sysctl_oid_t nami_kpi_sysctl_add_uint(const char *subsys, const char *name, uint32_t flags, unsigned int *ptr, const char *descr);
nami_sysctl_oid_t nami_kpi_sysctl_add_proc(const char *subsys, const char *name, uint32_t flags, const char *fmt, void *arg1, int arg2, nami_sysctl_handler_t h, const char *descr);
kern_return_t nami_kpi_task_shared_region_start(task_t task, uint64_t *start_out);
""",
    "nami_startup.h": """
#pragma once
#define NAMI_PHASE_COMMS 200
#define NAMI_STARTUP_ENTRY(phase, name, fn) static void (*const _keep_##fn)(void) __attribute__((unused)) = (fn)
""",
    "nami_nfc.h": """
#pragma once
#include <stdint.h>
#define NAMI_NFC_OPS_ABI_VERSION 1u
#define NAMI_OPS_INIT(ver, type) .abi_version = (ver), .abi_size = sizeof(type)
struct nami_nfc_ops {
    uint32_t abi_version;
    uint32_t abi_size;
    int (*uc_call)(uint32_t sel, uint32_t nin, uint64_t v);
    void (*uc_event)(int open, uint32_t type);
};
static inline int nami_nfc_register(const struct nami_nfc_ops *ops) { (void)ops; return 0; }
""",
}

HARNESS_C = r"""
#define ARM64_BOARD_CONFIG_NAMI 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Capture buffers for ctl_enqueuedata, VEN toggles, sleeps, and I2C writes. */
static uint8_t cap_up[8192];
static size_t cap_up_len;
static unsigned cap_up_calls;

static uint8_t cap_i2c_pkts[64][64];
static unsigned cap_i2c_lens[64];
static unsigned cap_i2c_cnt;
static bool (*cap_i2c_filter)(const uint8_t *, unsigned);

static int ven_events[32];
static unsigned ven_event_cnt;
static uint32_t sleep_events[32];
static unsigned sleep_event_cnt;

/* Stub implementations used by nami_periph_nfc.c */
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <sys/kern_control.h>
#include <nami_bus.h>
#include <nami_fdt.h>
#include <nami_kpi.h>

kern_return_t kernel_thread_start(thread_continue_t fn, void *arg, thread_t *out) {
    (void)fn; (void)arg;
    if (out) *out = (thread_t)1;
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t t) { (void)t; }
kern_return_t thread_terminate(thread_t t) { (void)t; return KERN_SUCCESS; }

errno_t ctl_register(struct kern_ctl_reg *reg, kern_ctl_ref *ref) {
    (void)reg;
    *ref = (kern_ctl_ref)0x1234;
    return 0;
}
errno_t ctl_deregister(kern_ctl_ref ref) { (void)ref; return 0; }
errno_t ctl_enqueuedata(kern_ctl_ref ref, u_int32_t unit, void *data, size_t len, uint32_t flags) {
    (void)ref; (void)unit; (void)flags;
    cap_up_calls++;
    if (cap_up_len + len <= sizeof(cap_up)) {
        memcpy(cap_up + cap_up_len, data, len);
        cap_up_len += len;
    }
    return 0;
}

static struct nami_i2c_bus { int ok; } stub_bus = { 1 };
nami_i2c_bus_t *nami_i2c_open_by_fdt_pa(uint64_t pa, uint32_t khz, uint32_t flags) {
    (void)pa; (void)khz; (void)flags;
    return &stub_bus;
}
int nami_i2c_set_tx_filter(nami_i2c_bus_t *b, uint8_t addr, nami_i2c_tx_filter_t fn) {
    (void)b; (void)addr;
    cap_i2c_filter = fn;
    return 0;
}
int nami_i2c_require_tx_filter(uint64_t pa, uint8_t addr, nami_i2c_tx_filter_t fn) {
    (void)pa; (void)addr;
    cap_i2c_filter = fn;
    return 0;
}
bool nami_i2c_ready(nami_i2c_bus_t *b) { return b != NULL; }
int nami_i2c_write_read(nami_i2c_bus_t *b, uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr) {
    (void)b; (void)addr; (void)rx; (void)nr;
    if (tx && nt) {
        if (cap_i2c_filter && !cap_i2c_filter(tx, nt)) {
            return EPERM;
        }
        if (cap_i2c_cnt < 64 && nt <= 64) {
            memcpy(cap_i2c_pkts[cap_i2c_cnt], tx, nt);
            cap_i2c_lens[cap_i2c_cnt] = nt;
            cap_i2c_cnt++;
        }
    }
    return 0;
}

static struct nami_gpio_ctrl { int ok; } stub_gpio = { 1 };
nami_gpio_ctrl_t *nami_gpio_find_by_phandle(uint32_t ph) { (void)ph; return &stub_gpio; }
nami_gpio_ctrl_t *nami_gpio_find_by_pa(uint64_t pa) { (void)pa; return &stub_gpio; }
nami_gpio_ctrl_t *nami_gpio_default(void) { return &stub_gpio; }
bool nami_gpio_ctrl_pin_ready(nami_gpio_ctrl_t *c, unsigned pin) { (void)c; (void)pin; return true; }
int nami_gpio_ctrl_get_info(nami_gpio_ctrl_t *c, unsigned pin, struct nami_gpio_info *out) {
    (void)c; (void)pin; memset(out, 0, sizeof(*out)); return 0;
}
int nami_gpio_ctrl_read(nami_gpio_ctrl_t *c, unsigned pin) { (void)c; (void)pin; return 0; }
int nami_gpio_ctrl_config(nami_gpio_ctrl_t *c, unsigned pin, uint32_t dir, uint32_t pull, uint32_t ma, uint32_t fn) {
    (void)c; (void)pin; (void)pull; (void)ma; (void)fn;
    if (ven_event_cnt < 32) {
        ven_events[ven_event_cnt++] = (dir & NAMI_GPIO_OUT_HIGH) ? 1 : 0;
    }
    return 0;
}

bool nami_fdt_available(void) { return true; }
nami_fdt_node_t nami_fdt_next_node(nami_fdt_node_t cur, const char *name) {
    (void)name;
    return cur == NAMI_FDT_NODE_INVALID ? 1 : NAMI_FDT_NODE_INVALID;
}
bool nami_fdt_node_enabled(nami_fdt_node_t n) { return n >= 1; }
bool nami_fdt_node_is_compatible(nami_fdt_node_t n, const char *compat) {
    return n == 1 && strcmp(compat, "st,st21nfc") == 0;
}
nami_fdt_node_t nami_fdt_parent(nami_fdt_node_t n) { return n == 1 ? 2 : NAMI_FDT_NODE_INVALID; }
bool nami_fdt_get_reg(nami_fdt_node_t n, unsigned idx, uint64_t *pa, uint64_t *sz) {
    (void)idx;
    if (n == 2 && pa) { *pa = 0x984000ULL; if (sz) *sz = 0x4000; return true; }
    return false;
}
bool nami_fdt_get_u32(nami_fdt_node_t n, const char *prop, uint32_t *out) {
    (void)n; (void)prop; if (out) *out = 1; return true;
}
bool nami_fdt_get_u32_index(nami_fdt_node_t n, const char *prop, unsigned idx, uint32_t *out) {
    (void)idx;
    if (n == 1 && strcmp(prop, "reg") == 0 && out) { *out = 0x08; return true; }
    return false;
}
bool nami_fdt_get_gpio(nami_fdt_node_t n, const char *prop, unsigned idx, nami_fdt_node_t *ctrl, uint32_t *pin, uint32_t *flags) {
    (void)n; (void)idx; (void)flags;
    if (ctrl) *ctrl = 2;
    if (strcmp(prop, "reset-gpios") == 0) { if (pin) *pin = 12; return true; }
    if (strcmp(prop, "irq-gpios") == 0) { if (pin) *pin = 34; return true; }
    return false;
}

struct nami_kpi_mtx { int dummy; };
static struct nami_kpi_mtx stub_mtx;
nami_kpi_mtx_t nami_kpi_mtx_alloc(const char *name) { (void)name; return &stub_mtx; }
void nami_kpi_mtx_lock(nami_kpi_mtx_t m) { (void)m; }
void nami_kpi_mtx_unlock(nami_kpi_mtx_t m) { (void)m; }
void nami_kpi_sleep_ms(uint32_t ms) {
    if (sleep_event_cnt < 32) sleep_events[sleep_event_cnt++] = ms;
}
int nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue, size_t valueSize, void *pValue, int *changed) {
    (void)req; (void)bigValue; (void)valueSize; (void)pValue; if (changed) *changed = 0; return 0;
}
nami_sysctl_oid_t nami_kpi_sysctl_add_uint(const char *subsys, const char *name, uint32_t flags, unsigned int *ptr, const char *descr) {
    (void)subsys; (void)name; (void)flags; (void)ptr; (void)descr; return NULL;
}
nami_sysctl_oid_t nami_kpi_sysctl_add_proc(const char *subsys, const char *name, uint32_t flags, const char *fmt, void *arg1, int arg2, nami_sysctl_handler_t h, const char *descr) {
    (void)subsys; (void)name; (void)flags; (void)fmt; (void)arg1; (void)arg2; (void)h; (void)descr; return NULL;
}
kern_return_t nami_kpi_task_shared_region_start(task_t task, uint64_t *start_out) {
    (void)task; (void)start_out; return -1;
}

/* Silence driver klog noise during unit tests unless debugging. */
#define printf(...) ((void)0)
#include "nami_periph_nfc.c"
#undef printf

static void reset_cap(void) {
    cap_up_len = 0;
    cap_up_calls = 0;
    cap_i2c_cnt = 0;
    ven_event_cnt = 0;
    sleep_event_cnt = 0;
}

static void send_host(const uint8_t *buf, size_t len) {
    struct stub_mbuf m = { .data = buf, .len = len, .next = NULL };
    (void)gw_ctl_send(gw_ctl, 1, NULL, &m, 0);
}

static void emit_hex(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        printf("%02x", buf[i]);
    }
    putchar('\n');
}

static void open_session(void) {
    struct sockaddr_ctl sac = { .sc_unit = 1 };
    void *ui = NULL;
    assert(gw_ctl_connect(gw_ctl, &sac, &ui) == 0);
}

static void close_session(void) {
    (void)gw_ctl_disconnect(gw_ctl, 1, NULL);
}

static size_t read_hex_stdin(uint8_t *out, size_t cap) {
    static char line[8192];
    if (!fgets(line, sizeof(line), stdin)) return 0;
    size_t n = 0;
    for (size_t i = 0; line[i] && line[i] != '\n' && line[i] != '\r'; ) {
        if (line[i] == ' ' || line[i] == '\t') { i++; continue; }
        unsigned v = 0;
        if (sscanf(line + i, "%2x", &v) != 1 || n >= cap) break;
        out[n++] = (uint8_t)v;
        i += 2;
    }
    return n;
}

int main(int argc, char **argv) {
    nfc_init_locks();
    assert(nfc_probe_fdt());
    assert(nfc_p1_set(1, "test") == 0);
    open_session();

    if (argc < 2) return 2;
    const char *mode = argv[1];

    if (strcmp(mode, "hdll") == 0) {
        /* Latch download mode via DownloadRequest(1) */
        assert(sweet_nfc_uc_call(1, 1, 1) == 0);
        uint8_t in[2048];
        size_t n;
        while ((n = read_hex_stdin(in, sizeof(in))) > 0) {
            reset_cap();
            send_host(in, n);
            emit_hex(cap_up, cap_up_len);
        }
        assert(sweet_nfc_uc_call(1, 1, 0) == 0);
        return 0;
    }

    if (strcmp(mode, "nci") == 0) {
        uint8_t in[2048];
        size_t n;
        while ((n = read_hex_stdin(in, sizeof(in))) > 0) {
            reset_cap();
            send_host(in, n);
            emit_hex(cap_up, cap_up_len);
        }
        return 0;
    }

    if (strcmp(mode, "nci_reconnect") == 0) {
        /* Write 2F 2B, read 2F 14, reconnect, read 2F 14 again -> zeros */
        const uint8_t set2b[] = { 0x2f, 0x2b, 0x09, 0x01, 0x02, 0x06, 0x42, 0x40, 0xde, 0xad, 0xbe, 0xef };
        const uint8_t get14[] = { 0x2f, 0x14, 0x02, 0x42, 0x40 };
        reset_cap(); send_host(set2b, sizeof(set2b)); emit_hex(cap_up, cap_up_len);
        reset_cap(); send_host(get14, sizeof(get14)); emit_hex(cap_up, cap_up_len);
        close_session();
        open_session();
        reset_cap(); send_host(get14, sizeof(get14)); emit_hex(cap_up, cap_up_len);
        return 0;
    }

    if (strcmp(mode, "power_toggle") == 0) {
        gw.chip_crc = true;
        persona_ri = 5;
        reset_cap();
        int r1 = sweet_nfc_uc_call(13, 1, 15000);
        printf("r1=%d ven=%u:%d,%d sleep=%u:%u crc=%d ri=%d\n",
            r1, ven_event_cnt, ven_events[0], ven_events[1],
            sleep_event_cnt, sleep_events[0], gw.chip_crc ? 1 : 0, persona_ri);

        /* Clamp > 1000 ms */
        reset_cap();
        int r2 = sweet_nfc_uc_call(13, 1, 5000000);
        printf("r2=%d sleep=%u\n", r2, sleep_events[0]);

        /* Default 15 ms when v == 0 */
        reset_cap();
        int r3 = sweet_nfc_uc_call(13, 1, 0);
        printf("r3=%d sleep=%u\n", r3, sleep_events[0]);

        /* Loader latch refuses PowerToggle */
        nfc_loader = true;
        int r4 = sweet_nfc_uc_call(13, 1, 15000);
        printf("r4=%d\n", r4);
        return 0;
    }

    if (strcmp(mode, "rdr_pbf") == 0) {
        /* Verify rdr_tx refuses >8B with nfc_reader=1 (RF_BUSLEN) and segments with nfc_reader=5 */
        assert(nfc_bus_init());
        gw.rf_active = true;
        rdr_on = true;
        const uint8_t apdu[13] = { 0x00, 0x00, 0x0a, 0x00, 0xa4, 0x04, 0x00, 0x05, 0x01, 0x02, 0x03, 0x04, 0x05 };

        nfc_reader = 1;
        reset_cap();
        int e1 = rdr_tx(apdu, sizeof(apdu), "apdu1");
        printf("e1=%d buslen=%u i2c=%u\n", e1, gw_refused[RF_BUSLEN], cap_i2c_cnt);

        nfc_reader = 5;
        reset_cap();
        int e2 = rdr_tx(apdu, sizeof(apdu), "apdu2");
        printf("e2=%d i2c=%u", e2, cap_i2c_cnt);
        for (unsigned i = 0; i < cap_i2c_cnt; i++) {
            putchar(' ');
            for (unsigned j = 0; j < cap_i2c_lens[i]; j++) {
                printf("%02x", cap_i2c_pkts[i][j]);
            }
        }
        putchar('\n');
        return 0;
    }

    return 3;
}
"""


class TestSys06NfcHdllNci(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("no C compiler available")
        cls._tmp = tempfile.TemporaryDirectory(prefix="sys06_nfc_")
        d = Path(cls._tmp.name)
        inc = d / "inc"
        for rel, body in STUB_HEADERS.items():
            p = inc / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(body)
        harness = d / "harness.c"
        harness.write_text(HARNESS_C)
        cls.exe = str(d / "harness")
        base = [
            cc,
            "-std=gnu11",
            "-Wall",
            "-Wextra",
            "-Wno-unused-function",
            "-Wno-unused-parameter",
            "-Wno-unused-variable",
            "-Wno-unused-but-set-variable",
            f"-I{inc}",
            f"-I{NFC_C.parent}",
            str(harness),
            "-o",
            cls.exe,
        ]
        san = subprocess.run(
            [*base, "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
            capture_output=True,
            text=True,
        )
        if san.returncode != 0:
            res = subprocess.run(base, capture_output=True, text=True)
            if res.returncode != 0:
                raise RuntimeError(f"failed to compile NFC harness:\n{res.stderr}")

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def run_harness(self, mode: str, hex_lines: list[str] | None = None) -> list[str]:
        inp = ("\n".join(hex_lines) + "\n") if hex_lines else ""
        r = subprocess.run([self.exe, mode], input=inp, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, f"harness failed ({mode}): stderr={r.stderr}")
        self.assertEqual(r.stderr, "", f"unexpected sanitizer/stderr output: {r.stderr}")
        return [line.strip() for line in r.stdout.splitlines()]

    def test_hdll_read_write_1028b_and_a7(self) -> None:
        # 1. HDLL 0xa2 READ (real NFRestoreService frame: rlen=0x0020)
        f_a2_32 = hdll_frame(bytes.fromhex("a2 00 20 00 80 1f 20 00"))
        # 2. HDLL 0xa2 READ max 256 B
        f_a2_256 = hdll_frame(bytes.fromhex("a2 00 00 01 00 00"))
        # 3. HDLL 0xc0 WRITE 550 B (0x0226, exceeded old 516 B buffer)
        f_c0_550 = hdll_frame(bytes([0xC0]) + bytes(549))
        # 4. HDLL 0xc0 WRITE max 1023 B payload + chunk flag bit 2 -> 1027 B wire frame (fits 1028 B buf)
        f_c0_1023 = hdll_frame(bytes([0xC0]) + bytes([0xAA]) * 1022, chunk=True)
        # 5. HDLL 0xa7 (real NFRestoreService finalize frame)
        f_a7 = hdll_frame(bytes([0xA7]) + bytes(12))
        # 6. HDLL 0xf1 GET_VERSION, 0xf2 GET_SESSION_STATE, 0xe0 CHECK_INTEGRITY
        f_ver = hdll_frame(bytes.fromhex("f1 00 00"))
        f_sess = hdll_frame(bytes.fromhex("f2 00 00"))
        f_integ = hdll_frame(bytes.fromhex("e0 00 00"))

        frames = [f_a2_32, f_a2_256, f_c0_550, f_c0_1023, f_a7, f_ver, f_sess, f_integ]
        outs = [bytes.fromhex(h) for h in self.run_harness("hdll", [f.hex() for f in frames])]

        def unwrap_hdll(rsp: bytes) -> bytes:
            self.assertGreaterEqual(len(rsp), 5)
            plen = ((rsp[0] & 0x03) << 8) | rsp[1]
            self.assertEqual(len(rsp), 2 + plen + 2)
            got_crc = (rsp[-2] << 8) | rsp[-1]
            self.assertEqual(got_crc, crc16_ccitt_false(rsp[:-2]))
            return rsp[2:-2]

        # 0xa2 READ (32 B): [0x00, 0x00, 0x20, 0x00, 32*0x00]
        p_a2_32 = unwrap_hdll(outs[0])
        self.assertEqual(len(p_a2_32), 4 + 32)
        self.assertEqual(p_a2_32[:4], bytes([0x00, 0x00, 0x20, 0x00]))
        self.assertEqual(p_a2_32[4:], bytes(32))

        # 0xa2 READ (256 B)
        p_a2_256 = unwrap_hdll(outs[1])
        self.assertEqual(len(p_a2_256), 4 + 256)
        self.assertEqual(p_a2_256[:4], bytes([0x00, 0x00, 0x00, 0x01]))

        # 0xc0 WRITE (550 B & 1023 B chunked) and 0xa7 -> status 0x00
        self.assertEqual(unwrap_hdll(outs[2]), b"\x00")
        self.assertEqual(unwrap_hdll(outs[3]), b"\x00")
        self.assertEqual(unwrap_hdll(outs[4]), b"\x00")

        # 0xf1 GET_VERSION -> status 00 + 9 data bytes with PN552_FW_02_01_6A (0x6a01)
        p_ver = unwrap_hdll(outs[5])
        self.assertEqual(len(p_ver), 10)
        self.assertEqual(p_ver[:3], bytes([0x00, 0x42, 0x02]))
        self.assertEqual(p_ver[8:10], bytes([0x6A, 0x01]))

        # 0xf2 GET_SESSION_STATE & 0xe0 CHECK_INTEGRITY
        self.assertEqual(unwrap_hdll(outs[6]), bytes([0x00, 0x00, 0x00, 0x11]))
        p_integ = unwrap_hdll(outs[7])
        self.assertEqual(len(p_integ), 32)
        self.assertEqual(p_integ[:2], bytes([0x00, 0x7F]))

    def test_2f14_length_no_underflow_and_2f2b_mirror(self) -> None:
        cmds = [
            # Initial 2F 14 query for transition reg {0x42, 0x40}
            "2f 14 02 42 40",
            # Short 2F 14 (no payload) must still return LL=7
            "2f 14 00",
            # 2F 2B SetRfCalData for key 0x4240 -> DE AD BE EF
            "2f 2b 09 01 02 06 42 40 de ad be ef",
            # Read back 0x4240 via 2F 14 -> DE AD BE EF
            "2f 14 02 42 40",
            # Update existing key 0x4240 -> 11 22 33 44
            "2f 2b 09 01 02 06 42 40 11 22 33 44",
            "2f 14 02 42 40",
            # Different key 0x4241 still returns zeroed 4 B
            "2f 14 02 42 41",
        ]
        # Also fill remaining 7 slots + 1 overflow key (9th distinct key) to verify bounds safety
        for idx in range(1, 9):
            cmds.append(f"2f 2b 09 01 02 06 43 {idx:02x} a0 b0 c0 {idx:02x}")
        cmds.append("2f 14 02 43 07")  # 8th total slot -> stored
        cmds.append("2f 14 02 43 08")  # 9th distinct key -> ignored, returns zeros

        outs = [bytes.fromhex(h) for h in self.run_harness("nci", cmds)]

        def check_4f14(rsp: bytes, expected_val: bytes) -> None:
            self.assertEqual(len(rsp), 10)
            self.assertEqual(rsp[:6], bytes([0x4F, 0x14, 0x07, 0x00, 0x01, 0x04]))
            # Verify libPN548_API _NFDriverApplyRFConfig out_len calculation never underflows:
            # phLibNfc_IoctlGetRfCfgProc sets out_len = LL - 2; caller allocates out_len - 1.
            ll = rsp[2]
            out_len = ll - 2
            self.assertEqual(out_len, 5)
            self.assertGreaterEqual(out_len - 1, 4)
            self.assertEqual(rsp[6:10], expected_val)

        check_4f14(outs[0], bytes(4))
        check_4f14(outs[1], bytes(4))
        self.assertEqual(outs[2], bytes.fromhex("4f 2b 01 00"))
        check_4f14(outs[3], bytes.fromhex("de ad be ef"))
        self.assertEqual(outs[4], bytes.fromhex("4f 2b 01 00"))
        check_4f14(outs[5], bytes.fromhex("11 22 33 44"))
        check_4f14(outs[6], bytes(4))
        check_4f14(outs[-2], bytes.fromhex("a0 b0 c0 07"))
        check_4f14(outs[-1], bytes(4))

        # Reconnect clears persona_txreg_n
        rc = [bytes.fromhex(h) for h in self.run_harness("nci_reconnect")]
        self.assertEqual(rc[0], bytes.fromhex("4f 2b 01 00"))
        check_4f14(rc[1], bytes.fromhex("de ad be ef"))
        check_4f14(rc[2], bytes(4))

    def test_cfg_n_32_set_and_get_config_mirror(self) -> None:
        # Mirror 32 distinct IDs: standard 1-byte IDs (< 0xa000, including 0x32, 0x80, 0x81)
        # and NXP 2-byte IDs (0xA0xx).
        std_ids = [0x32, 0x80, 0x81] + list(range(0x10, 0x10 + 21))  # 24 standard IDs
        nxp_ids = [0xA010 + i for i in range(8)]  # 8 NXP IDs -> 32 total == CFG_N
        cmds = []
        for idx, cid in enumerate(std_ids):
            val = (0x20 + idx) & 0xFF
            # 20 02 04 01 <id> 01 <val>
            cmds.append(f"20 02 04 01 {cid:02x} 01 {val:02x}")
        for idx, cid in enumerate(nxp_ids):
            val = (0xA0 + idx) & 0xFF
            # 20 02 05 01 <hi> <lo> 01 <val>
            cmds.append(f"20 02 05 01 {cid >> 8:02x} {cid & 0xFF:02x} 01 {val:02x}")
        for cid in std_ids:
            cmds.append(f"20 03 02 01 {cid:02x}")
        for cid in nxp_ids:
            cmds.append(f"20 03 03 01 {cid >> 8:02x} {cid & 0xFF:02x}")

        outs = [bytes.fromhex(h) for h in self.run_harness("nci", cmds)]
        for i in range(32):
            self.assertEqual(outs[i], bytes.fromhex("40 02 02 00 00"))
        for idx, cid in enumerate(std_ids):
            val = (0x20 + idx) & 0xFF
            self.assertEqual(outs[32 + idx], bytes([0x40, 0x03, 0x05, 0x00, 0x01, cid, 0x01, val]))
        for idx, cid in enumerate(nxp_ids):
            val = (0xA0 + idx) & 0xFF
            self.assertEqual(
                outs[32 + len(std_ids) + idx],
                bytes([0x40, 0x03, 0x06, 0x00, 0x01, cid >> 8, cid & 0xFF, 0x01, val]),
            )

    def test_2101_2102_listen_mode_routing_echo_and_crc(self) -> None:
        # 110 B routing table payload (matching nfcd's real 21 01 payload size)
        rtng_110 = bytes([0x00, 0x09]) + bytes((i * 7 + 3) & 0xFF for i in range(108))
        cmd_2101 = bytes([0x21, 0x01, len(rtng_110)]) + rtng_110
        cmd_2102 = bytes.fromhex("21 02 00")
        cmd_reset_keep = bytes.fromhex("20 00 01 00")
        cmd_reset_clear = bytes.fromhex("20 00 01 01")
        cmd_crc_on = bytes.fromhex("20 02 05 01 a0 bf 01 01")

        # 21 02 before 21 01 -> empty [00 00]
        # 21 01 (110 B) -> OK
        # 21 02 -> RSP OK + 61 02 NTF echoing exact 110 B
        # CORE_RESET keep-config (00) -> 21 02 still echoes 110 B
        # Turn chip CRC on (A0 BF = 01) -> 21 02 replies (41 02 + 61 02) both carry valid CRC16
        # CORE_RESET reset-config (01) -> clears saved routing back to [00 00]
        cmds = [
            cmd_2102.hex(),
            cmd_2101.hex(),
            cmd_2102.hex(),
            cmd_reset_keep.hex(),
            cmd_2102.hex(),
            cmd_crc_on.hex(),
            (cmd_2102 + crc16_ccitt_false(cmd_2102).to_bytes(2, "big")).hex(),
            (cmd_reset_clear + crc16_ccitt_false(cmd_reset_clear).to_bytes(2, "big")).hex(),
            (cmd_2102 + crc16_ccitt_false(cmd_2102).to_bytes(2, "big")).hex(),
        ]
        outs = [bytes.fromhex(h) for h in self.run_harness("nci", cmds)]

        self.assertEqual(
            split_nci_packets(outs[0]),
            [bytes.fromhex("41 02 01 00"), bytes.fromhex("61 02 02 00 00")],
        )
        self.assertEqual(outs[1], bytes.fromhex("41 01 01 00"))
        self.assertEqual(
            split_nci_packets(outs[2]),
            [bytes.fromhex("41 02 01 00"), bytes([0x61, 0x02, 110]) + rtng_110],
        )
        # Keep-config reset preserves routing table
        self.assertEqual(
            split_nci_packets(outs[4]),
            [bytes.fromhex("41 02 01 00"), bytes([0x61, 0x02, 110]) + rtng_110],
        )
        # Chip CRC16 on: both 41 02 RSP and 61 02 NTF carry valid CRC16 trailers
        self.assertEqual(
            split_nci_packets(outs[6], with_crc=True),
            [bytes.fromhex("41 02 01 00"), bytes([0x61, 0x02, 110]) + rtng_110],
        )
        # Reset-config (p[3] == 0x01) clears saved routing table
        self.assertEqual(
            split_nci_packets(outs[8], with_crc=True),
            [bytes.fromhex("41 02 01 00"), bytes.fromhex("61 02 02 00 00")],
        )

    def test_power_toggle_selector_13(self) -> None:
        lines = self.run_harness("power_toggle")
        self.assertEqual(lines[0], "r1=0 ven=2:0,1 sleep=1:15 crc=0 ri=-1")
        self.assertEqual(lines[1], "r2=0 sleep=1000")
        self.assertEqual(lines[2], "r3=0 sleep=15")
        self.assertEqual(lines[3], "r4=1")

    def test_reader_pbf_segmentation(self) -> None:
        lines = self.run_harness("rdr_pbf")
        # nfc_reader=1 refuses 13-byte APDU with EMSGSIZE and increments RF_BUSLEN
        self.assertIn("buslen=1 i2c=0", lines[0])
        self.assertFalse(lines[0].startswith("e1=0 "))
        # nfc_reader=5 segments 10-byte payload into two 5-byte PBF packets (0x10 then 0x00)
        parts = lines[1].split()
        self.assertEqual(parts[:2], ["e2=0", "i2c=2"])
        self.assertEqual(parts[2], "10000500a4040005")
        self.assertEqual(parts[3], "0000050102030405")

    def test_portable_kext_invariants(self) -> None:
        src = NFC_C.read_text()
        toml = KEXT_TOML.read_text()
        self.assertRegex(toml, r'version\s*=\s*"2\.0\.2"')
        self.assertRegex(toml, r'class\s*=\s*"portable"')
        self.assertRegex(toml, r'kpi_abi_version\s*=\s*2')
        # Zero static SYSCTL_* OIDs or direct XNU lck_mtx_* calls in portable kext
        self.assertIsNone(re.search(r"^\s*SYSCTL_(PROC|UINT|INT|STRING|QUAD)\b", src, re.M))
        self.assertIsNone(re.search(r"\blck_(grp|mtx)_", src))
        self.assertNotIn("NAMI_SYSCTL_REGISTER", src)


if __name__ == "__main__":
    unittest.main()

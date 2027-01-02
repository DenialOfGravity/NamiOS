// Adreno A7xx (A730 / A740 / A750) PM4 packet fields, 2D blitter, compute, and sysmem 3D registers (SYS-77 Stage 3C/3D).
// SPDX-License-Identifier: MIT
//
// Grounded directly in upstream Mesa 25.0.7 generated register headers (a6xx.xml.h, adreno_pm4.xml.h) and
// validated by metal/tools/check-a6xx.py. On Adreno 7xx the A6xx HLSQ block (0xb800..0xbfff) was merged into SP
// (0xa8xx / 0xa9xx / 0xabxx): Mesa 25.0.7 retains the REG_A7XX_HLSQ_* names in a6xx.xml for those relocated SP
// registers, while legacy A6xx 0xb800..0xbfff offsets must never be written on A7xx.
#pragma once

#include <cstdint>

#include "hakios-metal/a6xx_render_helpers.hpp"

namespace hakios::metal::a6xx {

// --- A7xx PM4 packet enums & fields (adreno_pm4.xml.h) -------------------------------------------------------------------

enum cp_thread : uint32_t {
    CP_SET_THREAD_BR = 1,                                              // adreno_pm4.xml.h:604  Binning/Rendering pipe
    CP_SET_THREAD_BV = 2,                                              // adreno_pm4.xml.h:605  Binning Visibility pipe
    CP_SET_THREAD_BOTH = 3,                                            // adreno_pm4.xml.h:606  both BR and BV
};

// CP_THREAD_CONTROL (opcode 0x17, 1 word): selects BR/BV execution pipe and sync/concurrent-binning flags
inline constexpr uint32_t CP_THREAD_CONTROL_0_THREAD__MASK = 0x00000003;             // adreno_pm4.xml.h:3041
inline constexpr uint32_t CP_THREAD_CONTROL_0_THREAD__SHIFT = 0;                     // adreno_pm4.xml.h:3042
inline constexpr uint32_t CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE = 0x08000000;   // adreno_pm4.xml.h:3047
inline constexpr uint32_t CP_THREAD_CONTROL_0_SYNC_THREADS = 0x80000000;             // adreno_pm4.xml.h:3048
constexpr uint32_t CP_THREAD_CONTROL_0_THREAD(cp_thread v) {
    return field(v, CP_THREAD_CONTROL_0_THREAD__SHIFT, CP_THREAD_CONTROL_0_THREAD__MASK);
}
constexpr uint32_t a7xxThreadControl0(cp_thread thread, bool syncThreads = false, bool concurrentBinDisable = false) {
    return CP_THREAD_CONTROL_0_THREAD(thread) |
           (syncThreads ? CP_THREAD_CONTROL_0_SYNC_THREADS : 0u) |
           (concurrentBinDisable ? CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE : 0u);
}

// CP_EVENT_WRITE7 (opcode 0x46 on A7xx — same opcode slot as A2xx-A6xx CP_EVENT_WRITE in adreno_pm4.xml:311):
// 1 word (no memory write), 4 words (32-bit write or timestamp), or 5 words (64-bit write).
enum event_write_src : uint32_t {
    EV_WRITE_USER_32B = 0,                                             // adreno_pm4.xml.h:490  write 32-bit payload_0
    EV_WRITE_USER_64B = 1,                                             // adreno_pm4.xml.h:491  write 64-bit payload_0..1
    EV_WRITE_TIMESTAMP_SUM = 2,                                        // adreno_pm4.xml.h:492
    EV_WRITE_ALWAYSON = 3,                                             // adreno_pm4.xml.h:493  write 64-bit always-on counter
    EV_WRITE_REGS_CONTENT = 4,                                         // adreno_pm4.xml.h:494
};

enum event_write_dst : uint32_t {
    EV_DST_RAM = 0,                                                    // adreno_pm4.xml.h:498
    EV_DST_ONCHIP = 1,                                                 // adreno_pm4.xml.h:499
};

inline constexpr uint32_t CP_EVENT_WRITE7_0_EVENT__MASK = 0x000000ff;                // adreno_pm4.xml.h:2361
inline constexpr uint32_t CP_EVENT_WRITE7_0_EVENT__SHIFT = 0;                        // adreno_pm4.xml.h:2362
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_SAMPLE_COUNT = 0x00001000;         // adreno_pm4.xml.h:2367
inline constexpr uint32_t CP_EVENT_WRITE7_0_SAMPLE_COUNT_END_OFFSET = 0x00002000;    // adreno_pm4.xml.h:2368
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_ACCUM_SAMPLE_COUNT_DIFF = 0x00004000; // adreno_pm4.xml.h:2369
inline constexpr uint32_t CP_EVENT_WRITE7_0_INC_BV_COUNT = 0x00010000;               // adreno_pm4.xml.h:2370
inline constexpr uint32_t CP_EVENT_WRITE7_0_INC_BR_COUNT = 0x00020000;               // adreno_pm4.xml.h:2371
inline constexpr uint32_t CP_EVENT_WRITE7_0_CLEAR_RENDER_RESOURCE = 0x00040000;      // adreno_pm4.xml.h:2372
inline constexpr uint32_t CP_EVENT_WRITE7_0_CLEAR_LRZ_RESOURCE = 0x00080000;         // adreno_pm4.xml.h:2373
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_SRC__MASK = 0x00700000;            // adreno_pm4.xml.h:2374
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_SRC__SHIFT = 20;                   // adreno_pm4.xml.h:2375
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_DST__MASK = 0x01000000;            // adreno_pm4.xml.h:2380
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_DST__SHIFT = 24;                   // adreno_pm4.xml.h:2381
inline constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_ENABLED = 0x08000000;              // adreno_pm4.xml.h:2386
inline constexpr uint32_t CP_EVENT_WRITE7_0_IRQ = 0x80000000;                        // adreno_pm4.xml.h:2387

constexpr uint32_t CP_EVENT_WRITE7_0_EVENT(vgt_event_type v) {
    return field(v, CP_EVENT_WRITE7_0_EVENT__SHIFT, CP_EVENT_WRITE7_0_EVENT__MASK);
}
constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_SRC(event_write_src v) {
    return field(v, CP_EVENT_WRITE7_0_WRITE_SRC__SHIFT, CP_EVENT_WRITE7_0_WRITE_SRC__MASK);
}
constexpr uint32_t CP_EVENT_WRITE7_0_WRITE_DST(event_write_dst v) {
    return field(v, CP_EVENT_WRITE7_0_WRITE_DST__SHIFT, CP_EVENT_WRITE7_0_WRITE_DST__MASK);
}
constexpr uint32_t a7xxEventWrite7_0(vgt_event_type event, bool writeEnabled = false,
                                     event_write_src src = EV_WRITE_USER_32B,
                                     event_write_dst dst = EV_DST_RAM,
                                     bool irq = false) {
    return CP_EVENT_WRITE7_0_EVENT(event) |
           (writeEnabled ? (CP_EVENT_WRITE7_0_WRITE_ENABLED | CP_EVENT_WRITE7_0_WRITE_SRC(src) | CP_EVENT_WRITE7_0_WRITE_DST(dst)) : 0u) |
           (irq ? CP_EVENT_WRITE7_0_IRQ : 0u);
}

// CP_WAIT_TIMESTAMP (opcode 0x14 on A7xx — replaces A6xx CP_WAIT_MEM_GTE)
enum ts_wait_value_src : uint32_t {
    TS_WAIT_GE_32B = 0,                                                // adreno_pm4.xml.h:580
    TS_WAIT_GE_64B = 1,                                                // adreno_pm4.xml.h:581
    TS_WAIT_GE_TIMESTAMP_SUM = 2,                                      // adreno_pm4.xml.h:582
};

enum ts_wait_type : uint32_t {
    TS_WAIT_RAM = 0,                                                   // adreno_pm4.xml.h:586
    TS_WAIT_ONCHIP = 1,                                                // adreno_pm4.xml.h:587
};

inline constexpr uint32_t CP_WAIT_TIMESTAMP_0_WAIT_VALUE_SRC__MASK = 0x00000003;     // adreno_pm4.xml.h:2945
inline constexpr uint32_t CP_WAIT_TIMESTAMP_0_WAIT_VALUE_SRC__SHIFT = 0;             // adreno_pm4.xml.h:2946
inline constexpr uint32_t CP_WAIT_TIMESTAMP_0_WAIT_DST__MASK = 0x00000010;           // adreno_pm4.xml.h:2951
inline constexpr uint32_t CP_WAIT_TIMESTAMP_0_WAIT_DST__SHIFT = 4;                   // adreno_pm4.xml.h:2952
constexpr uint32_t CP_WAIT_TIMESTAMP_0_WAIT_VALUE_SRC(ts_wait_value_src v) {
    return field(v, CP_WAIT_TIMESTAMP_0_WAIT_VALUE_SRC__SHIFT, CP_WAIT_TIMESTAMP_0_WAIT_VALUE_SRC__MASK);
}
constexpr uint32_t CP_WAIT_TIMESTAMP_0_WAIT_DST(ts_wait_type v) {
    return field(v, CP_WAIT_TIMESTAMP_0_WAIT_DST__SHIFT, CP_WAIT_TIMESTAMP_0_WAIT_DST__MASK);
}

// --- A7xx SP_CS & relocated HLSQ registers (a6xx.xml.h, variants="A7XX-") ------------------------------------------------
// All A6xx HLSQ compute registers (0xb980..0xb9d0, 0xbb08) moved into the SP address range (0xa9c6..0xa9df, 0xab1f).
// Shared SP registers unchanged in address on A7xx: SP_CS_CTRL_REG0 (0xa9b0), SP_CS_CTRL_REG1 (0xa9b1),
// SP_CS_OBJ_FIRST_EXEC_OFFSET (0xa9b3), SP_CS_OBJ_START (0xa9b4), SP_CS_PVT_MEM_PARAM/ADDR/SIZE (0xa9b6..0xa9b9),
// SP_CS_TEX_COUNT (0xa9ba), SP_CS_CONFIG (0xa9bb), SP_CS_INSTRLEN (0xa9bc), SP_CS_PVT_MEM_HW_STACK_OFFSET (0xa9bd),
// SP_CS_CNTL_0 (0xa9c2), SP_CS_TEX_SAMP (0xa9e2), SP_CS_TEX_CONST (0xa9e6), SP_CS_IBO (0xa9f2), SP_CS_IBO_COUNT (0xaa00),
// SP_MODE_CONTROL (0xab00), SP_FS_INSTRLEN (0xab05), SP_FLOAT_CNTL (0xae04), SP_PERFCTR_ENABLE (0xae0f),
// SP_PS_TP_BORDER_COLOR_BASE_ADDR (0xb180), SP_TP_BORDER_COLOR_BASE_ADDR (0xb302), SP_TP_MODE_CNTL (0xb309).

enum a7xx_workitem_rast_order : uint32_t {
    WORKITEMRASTORDER_LINEAR = 0,                                      // a6xx.xml.h:2311
    WORKITEMRASTORDER_TILED = 1,                                       // a6xx.xml.h:2312
};

inline constexpr uint32_t REG_A7XX_SP_CS_UNKNOWN_A9BE = 0xa9be;                      // a6xx.xml.h:9243
inline constexpr uint32_t REG_A7XX_SP_CS_VGPR_CONFIG = 0xa9c5;                       // a6xx.xml.h:9246

// A7XX_SP_CS_CNTL_1 shares address 0xa9c3 with A6XX_SP_CS_CNTL_1, but THREADSIZE shifts from bit 9 to bit 8 and
// WORKITEMRASTORDER is added at bit 15.
inline constexpr uint32_t REG_A7XX_SP_CS_CNTL_1 = 0xa9c3;                            // a6xx.xml.h:9293
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_LINEARLOCALIDREGID__MASK = 0x000000ff;   // a6xx.xml.h:9294
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_LINEARLOCALIDREGID__SHIFT = 0;           // a6xx.xml.h:9295
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_THREADSIZE__MASK = 0x00000100;           // a6xx.xml.h:9300
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_THREADSIZE__SHIFT = 8;                   // a6xx.xml.h:9301
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_THREADSIZE_SCALAR = 0x00000200;          // a6xx.xml.h:9306
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_WORKITEMRASTORDER__MASK = 0x00008000;    // a6xx.xml.h:9307
inline constexpr uint32_t A7XX_SP_CS_CNTL_1_WORKITEMRASTORDER__SHIFT = 15;           // a6xx.xml.h:9308
constexpr uint32_t A7XX_SP_CS_CNTL_1_LINEARLOCALIDREGID(uint32_t regid) {
    return field(regid, A7XX_SP_CS_CNTL_1_LINEARLOCALIDREGID__SHIFT, A7XX_SP_CS_CNTL_1_LINEARLOCALIDREGID__MASK);
}
constexpr uint32_t A7XX_SP_CS_CNTL_1_THREADSIZE(a6xx_threadsize v) {
    return field(v, A7XX_SP_CS_CNTL_1_THREADSIZE__SHIFT, A7XX_SP_CS_CNTL_1_THREADSIZE__MASK);
}
constexpr uint32_t A7XX_SP_CS_CNTL_1_WORKITEMRASTORDER(a7xx_workitem_rast_order v) {
    return field(v, A7XX_SP_CS_CNTL_1_WORKITEMRASTORDER__SHIFT, A7XX_SP_CS_CNTL_1_WORKITEMRASTORDER__MASK);
}

// Bindless base arrays on A7xx: 8 sets (0..7) at 0xa9e8 (compute, no HLSQ mirror) and 0xab0a (graphics, shifted from 0xab10)
inline constexpr uint32_t REG_A7XX_SP_CS_BINDLESS_BASE = 0xa9e8;                     // a6xx.xml.h:9345
inline constexpr uint32_t REG_A7XX_SP_CS_BINDLESS_BASE__STRIDE = 2;                  // a6xx.xml.h:9345
inline constexpr uint32_t REG_A7XX_SP_BINDLESS_BASE = 0xab0a;                        // a6xx.xml.h:9494
inline constexpr uint32_t REG_A7XX_SP_BINDLESS_BASE__STRIDE = 2;                     // a6xx.xml.h:9494
constexpr uint32_t regA7xxSpCsBindlessBase(uint32_t i) {
    return REG_A7XX_SP_CS_BINDLESS_BASE + REG_A7XX_SP_CS_BINDLESS_BASE__STRIDE * i;
}
constexpr uint32_t regA7xxSpBindlessBase(uint32_t i) {
    return REG_A7XX_SP_BINDLESS_BASE + REG_A7XX_SP_BINDLESS_BASE__STRIDE * i;
}

// Relocated HLSQ FS/control/CS registers in SP range (0xa9c6..0xa9df, 0xab03, 0xab1f)
inline constexpr uint32_t REG_A7XX_HLSQ_FS_CNTL_0 = 0xa9c6;                          // a6xx.xml.h:10511
inline constexpr uint32_t REG_A7XX_HLSQ_CONTROL_1_REG = 0xa9c7;                      // a6xx.xml.h:10527
inline constexpr uint32_t REG_A7XX_HLSQ_CONTROL_2_REG = 0xa9c8;                      // a6xx.xml.h:10536
inline constexpr uint32_t REG_A7XX_HLSQ_CONTROL_3_REG = 0xa9c9;                      // a6xx.xml.h:10563
inline constexpr uint32_t REG_A7XX_HLSQ_CONTROL_4_REG = 0xa9ca;                      // a6xx.xml.h:10590
inline constexpr uint32_t REG_A7XX_HLSQ_CONTROL_5_REG = 0xa9cb;                      // a6xx.xml.h:10617

inline constexpr uint32_t REG_A7XX_HLSQ_CS_CNTL = 0xa9cd;                            // a6xx.xml.h:10632
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_CONSTLEN__MASK = 0x000000ff;             // a6xx.xml.h:10633
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_CONSTLEN__SHIFT = 0;                     // a6xx.xml.h:10634
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_CONSTLEN__SCALE = 2;                     // a6xx.xml.h:10635
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_ENABLED = 0x00000100;                    // a6xx.xml.h:10640
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_READ_IMM_SHARED_CONSTS = 0x00000200;     // a6xx.xml.h:10641
constexpr uint32_t A7XX_HLSQ_CS_CNTL_CONSTLEN(uint32_t vec4s) {
    return field(vec4s >> A7XX_HLSQ_CS_CNTL_CONSTLEN__SCALE, A7XX_HLSQ_CS_CNTL_CONSTLEN__SHIFT, A7XX_HLSQ_CS_CNTL_CONSTLEN__MASK);
}

inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_0 = 0xa9d4;                       // a6xx.xml.h:10778
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_KERNELDIM__MASK = 0x00000003;       // a6xx.xml.h:10779
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_KERNELDIM__SHIFT = 0;               // a6xx.xml.h:10780
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX__MASK = 0x00000ffc;      // a6xx.xml.h:10785
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX__SHIFT = 2;              // a6xx.xml.h:10786
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY__MASK = 0x003ff000;      // a6xx.xml.h:10791
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY__SHIFT = 12;             // a6xx.xml.h:10792
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ__MASK = 0xffc00000;      // a6xx.xml.h:10797
inline constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ__SHIFT = 22;             // a6xx.xml.h:10798
constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_KERNELDIM(uint32_t dim) {
    return field(dim, A7XX_HLSQ_CS_NDRANGE_0_KERNELDIM__SHIFT, A7XX_HLSQ_CS_NDRANGE_0_KERNELDIM__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX(uint32_t minusOne) {
    return field(minusOne, A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX__SHIFT, A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY(uint32_t minusOne) {
    return field(minusOne, A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY__SHIFT, A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(uint32_t minusOne) {
    return field(minusOne, A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ__SHIFT, A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ__MASK);
}

inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_1 = 0xa9d5;                       // a6xx.xml.h:10805
inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_2 = 0xa9d6;                       // a6xx.xml.h:10814
inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_3 = 0xa9d7;                       // a6xx.xml.h:10823
inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_4 = 0xa9d8;                       // a6xx.xml.h:10832
inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_5 = 0xa9d9;                       // a6xx.xml.h:10841
inline constexpr uint32_t REG_A7XX_HLSQ_CS_NDRANGE_6 = 0xa9da;                       // a6xx.xml.h:10850

inline constexpr uint32_t REG_A7XX_HLSQ_CS_CNTL_1 = 0xa9db;                          // a6xx.xml.h:10868
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_LINEARLOCALIDREGID__MASK = 0x000000ff; // a6xx.xml.h:10869
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_LINEARLOCALIDREGID__SHIFT = 0;         // a6xx.xml.h:10870
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_THREADSIZE__MASK = 0x00000200;         // a6xx.xml.h:10875
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_THREADSIZE__SHIFT = 9;                 // a6xx.xml.h:10876
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WORKGROUPRASTORDERZFIRSTEN = 0x00000800; // a6xx.xml.h:10881
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WGTILEWIDTH__MASK = 0x03f00000;        // a6xx.xml.h:10882
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WGTILEWIDTH__SHIFT = 20;               // a6xx.xml.h:10883
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WGTILEHEIGHT__MASK = 0xfc000000;       // a6xx.xml.h:10888
inline constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WGTILEHEIGHT__SHIFT = 26;              // a6xx.xml.h:10889
constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_LINEARLOCALIDREGID(uint32_t regid) {
    return field(regid, A7XX_HLSQ_CS_CNTL_1_LINEARLOCALIDREGID__SHIFT, A7XX_HLSQ_CS_CNTL_1_LINEARLOCALIDREGID__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_THREADSIZE(a6xx_threadsize v) {
    return field(v, A7XX_HLSQ_CS_CNTL_1_THREADSIZE__SHIFT, A7XX_HLSQ_CS_CNTL_1_THREADSIZE__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WGTILEWIDTH(uint32_t w) {
    return field(w, A7XX_HLSQ_CS_CNTL_1_WGTILEWIDTH__SHIFT, A7XX_HLSQ_CS_CNTL_1_WGTILEWIDTH__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_CNTL_1_WGTILEHEIGHT(uint32_t h) {
    return field(h, A7XX_HLSQ_CS_CNTL_1_WGTILEHEIGHT__SHIFT, A7XX_HLSQ_CS_CNTL_1_WGTILEHEIGHT__MASK);
}

inline constexpr uint32_t REG_A7XX_HLSQ_CS_KERNEL_GROUP_X = 0xa9dc;                  // a6xx.xml.h:10859
inline constexpr uint32_t REG_A7XX_HLSQ_CS_KERNEL_GROUP_Y = 0xa9dd;                  // a6xx.xml.h:10862
inline constexpr uint32_t REG_A7XX_HLSQ_CS_KERNEL_GROUP_Z = 0xa9de;                  // a6xx.xml.h:10865

inline constexpr uint32_t REG_A7XX_HLSQ_CS_LAST_LOCAL_SIZE = 0xa9df;                 // a6xx.xml.h:10896
inline constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEX__MASK = 0x00000ffc; // a6xx.xml.h:10897
inline constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEX__SHIFT = 2;        // a6xx.xml.h:10898
inline constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEY__MASK = 0x003ff000; // a6xx.xml.h:10903
inline constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEY__SHIFT = 12;       // a6xx.xml.h:10904
inline constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEZ__MASK = 0xffc00000; // a6xx.xml.h:10909
inline constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEZ__SHIFT = 22;       // a6xx.xml.h:10910
constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEX(uint32_t minusOne) {
    return field(minusOne, A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEX__SHIFT, A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEX__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEY(uint32_t minusOne) {
    return field(minusOne, A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEY__SHIFT, A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEY__MASK);
}
constexpr uint32_t A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEZ(uint32_t minusOne) {
    return field(minusOne, A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEZ__SHIFT, A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEZ__MASK);
}

inline constexpr uint32_t REG_A7XX_HLSQ_FS_CNTL = 0xab03;                            // a6xx.xml.h:11085

inline constexpr uint32_t REG_A7XX_HLSQ_INVALIDATE_CMD = 0xab1f;                     // a6xx.xml.h:11050
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_VS_STATE = 0x00000001;            // a6xx.xml.h:11051
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_HS_STATE = 0x00000002;            // a6xx.xml.h:11052
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_DS_STATE = 0x00000004;            // a6xx.xml.h:11053
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_GS_STATE = 0x00000008;            // a6xx.xml.h:11054
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_FS_STATE = 0x00000010;            // a6xx.xml.h:11055
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_CS_STATE = 0x00000020;            // a6xx.xml.h:11056
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_CS_IBO = 0x00000040;              // a6xx.xml.h:11057
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_GFX_IBO = 0x00000080;             // a6xx.xml.h:11058
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_CS_BINDLESS__MASK = 0x0001fe00;   // a6xx.xml.h:11059
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_CS_BINDLESS__SHIFT = 9;           // a6xx.xml.h:11060
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS__MASK = 0x01fe0000;  // a6xx.xml.h:11065
inline constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS__SHIFT = 17;         // a6xx.xml.h:11066
constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_CS_BINDLESS(uint32_t mask) {
    return field(mask, A7XX_HLSQ_INVALIDATE_CMD_CS_BINDLESS__SHIFT, A7XX_HLSQ_INVALIDATE_CMD_CS_BINDLESS__MASK);
}
constexpr uint32_t A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS(uint32_t mask) {
    return field(mask, A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS__SHIFT, A7XX_HLSQ_INVALIDATE_CMD_GFX_BINDLESS__MASK);
}

// --- A7xx compute state word helpers (computerator/a6xx.cc, fd6_compute.cc, tu_cmd_buffer.cc) ----------------------------

constexpr uint32_t a7xxHlsqCsCntl(uint32_t constlenVec4) {
    const uint32_t aligned = (constlenVec4 + 3u) & ~3u;
    return A7XX_HLSQ_CS_CNTL_CONSTLEN(aligned) | A7XX_HLSQ_CS_CNTL_ENABLED;
}

constexpr uint32_t a7xxSpCsCntl1(a6xx_threadsize threadsize,
                                 a7xx_workitem_rast_order rastOrder = WORKITEMRASTORDER_LINEAR,
                                 uint32_t linearLocalIdRegid = kRegidNone) {
    return A7XX_SP_CS_CNTL_1_LINEARLOCALIDREGID(linearLocalIdRegid) |
           A7XX_SP_CS_CNTL_1_THREADSIZE(threadsize) |
           A7XX_SP_CS_CNTL_1_WORKITEMRASTORDER(rastOrder);
}

constexpr uint32_t a7xxHlsqCsTileHeight(uint32_t localSizeY) {
    return (localSizeY % 8u == 0u) ? 3u : (localSizeY % 4u == 0u) ? 5u : (localSizeY % 2u == 0u) ? 9u : 17u;
}

constexpr uint32_t a7xxHlsqCsCntl1(a6xx_threadsize threadsize, uint32_t localSizeY,
                                   uint32_t linearLocalIdRegid = kRegidNone) {
    return A7XX_HLSQ_CS_CNTL_1_LINEARLOCALIDREGID(linearLocalIdRegid) |
           A7XX_HLSQ_CS_CNTL_1_THREADSIZE(threadsize) |
           A7XX_HLSQ_CS_CNTL_1_WORKGROUPRASTORDERZFIRSTEN |
           A7XX_HLSQ_CS_CNTL_1_WGTILEWIDTH(4u) |
           A7XX_HLSQ_CS_CNTL_1_WGTILEHEIGHT(a7xxHlsqCsTileHeight(localSizeY));
}

constexpr uint32_t a7xxNdrange0(uint32_t dimensions, uint32_t localX, uint32_t localY, uint32_t localZ) {
    return A7XX_HLSQ_CS_NDRANGE_0_KERNELDIM(dimensions) |
           A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX(localX - 1u) |
           A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY(localY - 1u) |
           A7XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(localZ - 1u);
}

constexpr uint32_t a7xxLastLocalSize(uint32_t localX, uint32_t localY, uint32_t localZ) {
    return A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEX(localX - 1u) |
           A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEY(localY - 1u) |
           A7XX_HLSQ_CS_LAST_LOCAL_SIZE_LOCALSIZEZ(localZ - 1u);
}

// --- A7xx 2D blitter registers (a6xx.xml.h, tu_clear_blit.cc) ------------------------------------------------------------
// Shared addresses unchanged on A7xx: RB_2D_BLIT_CNTL (0x8c00), RB_2D_UNKNOWN_8C01 (0x8c01), RB_2D_DST_INFO (0x8c17),
// RB_2D_DST (0x8c18), RB_2D_DST_PITCH (0x8c1a), RB_2D_DST_FLAGS (0x8c1e), RB_2D_SRC_SOLID_C0..3 (0x8c2c..0x8c2f),
// GRAS_2D_BLIT_CNTL (0x8400), GRAS_2D_SRC_TL_X..GRAS_2D_DST_BR (0x8401..0x8406).
// Relocated/changed on A7xx: SP_2D_DST_FORMAT (0xa9bf), SP_PS_2D_SRC_* (0xb2c0..0xb2d1), TPL1_2D_SRC_CNTL (0xb2d2).
// Note: A7XX_SP_PS_2D_SRC_PITCH_PITCH shifts byte pitch << 3 with NO >> 6 scale (unlike A6XX's (pitch >> 6) << 9).

inline constexpr uint32_t REG_A7XX_SP_2D_DST_FORMAT = 0xa9bf;                         // a6xx.xml.h:9540  same bitfields as A6XX_SP_2D_DST_FORMAT
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_NORM = 0x00000001;                    // a6xx.xml.h:9541
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_SINT = 0x00000002;                    // a6xx.xml.h:9542
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_UINT = 0x00000004;                    // a6xx.xml.h:9543
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_COLOR_FORMAT__MASK = 0x000007f8;      // a6xx.xml.h:9544
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_COLOR_FORMAT__SHIFT = 3;              // a6xx.xml.h:9545
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_SRGB = 0x00000800;                    // a6xx.xml.h:9550
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_MASK__MASK = 0x0000f000;              // a6xx.xml.h:9551
inline constexpr uint32_t A7XX_SP_2D_DST_FORMAT_MASK__SHIFT = 12;                     // a6xx.xml.h:9552

inline constexpr uint32_t REG_A7XX_SP_PS_2D_SRC_INFO = 0xb2c0;                        // a6xx.xml.h:9914
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_COLOR_FORMAT__MASK = 0x000000ff;     // a6xx.xml.h:9915
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_COLOR_FORMAT__SHIFT = 0;             // a6xx.xml.h:9916
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK = 0x00000300;        // a6xx.xml.h:9921
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT = 8;                // a6xx.xml.h:9922
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__MASK = 0x00000c00;       // a6xx.xml.h:9927
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_COLOR_SWAP__SHIFT = 10;              // a6xx.xml.h:9928
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_FLAGS = 0x00001000;                  // a6xx.xml.h:9933
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_SRGB = 0x00002000;                   // a6xx.xml.h:9934
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_SAMPLES__MASK = 0x0000c000;          // a6xx.xml.h:9935
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_SAMPLES__SHIFT = 14;                 // a6xx.xml.h:9936
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_FILTER = 0x00010000;                 // a6xx.xml.h:9941
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_SAMPLES_AVERAGE = 0x00040000;        // a6xx.xml.h:9943
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_UNK20 = 0x00100000;                  // a6xx.xml.h:9945
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_INFO_UNK22 = 0x00400000;                  // a6xx.xml.h:9947

inline constexpr uint32_t REG_A7XX_SP_PS_2D_SRC_SIZE = 0xb2c1;                        // a6xx.xml.h:9958
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_SIZE_WIDTH__MASK = 0x00007fff;            // a6xx.xml.h:9959
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_SIZE_WIDTH__SHIFT = 0;                    // a6xx.xml.h:9960
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_SIZE_HEIGHT__MASK = 0x3fff8000;           // a6xx.xml.h:9965
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_SIZE_HEIGHT__SHIFT = 15;                  // a6xx.xml.h:9966

inline constexpr uint32_t REG_A7XX_SP_PS_2D_SRC = 0xb2c2;                             // a6xx.xml.h:9973  64-bit LO/HI
inline constexpr uint32_t REG_A7XX_SP_PS_2D_SRC_PITCH = 0xb2c4;                       // a6xx.xml.h:9976
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_PITCH_PITCH__MASK = 0x00fffff8;           // a6xx.xml.h:9977  byte pitch << 3 (unscaled)
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_PITCH_PITCH__SHIFT = 3;                   // a6xx.xml.h:9978
inline constexpr uint32_t REG_A7XX_SP_PS_2D_SRC_FLAGS = 0xb2ca;                       // a6xx.xml.h:10030 64-bit LO/HI
inline constexpr uint32_t REG_A7XX_SP_PS_2D_SRC_FLAGS_PITCH = 0xb2cc;                 // a6xx.xml.h:10033
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_FLAGS_PITCH__MASK = 0x000000ff;           // a6xx.xml.h:10034
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_FLAGS_PITCH__SHIFT = 0;                   // a6xx.xml.h:10035
inline constexpr uint32_t A7XX_SP_PS_2D_SRC_FLAGS_PITCH__SCALE = 6;                   // a6xx.xml.h:10036 >> 6
inline constexpr uint32_t REG_A7XX_SP_PS_2D_WINDOW_OFFSET = 0xb2d1;                   // a6xx.xml.h:10082

inline constexpr uint32_t REG_A7XX_TPL1_2D_SRC_CNTL = 0xb2d2;                         // a6xx.xml.h:10097
inline constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_RAW_COPY = 0x00000001;                // a6xx.xml.h:10098
inline constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_START_OFFSET_TEXELS__MASK = 0x003f0000;  // a6xx.xml.h:10099
inline constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_START_OFFSET_TEXELS__SHIFT = 16;      // a6xx.xml.h:10100
inline constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_TYPE__MASK = 0xe0000000;              // a6xx.xml.h:10105
inline constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_TYPE__SHIFT = 29;                     // a6xx.xml.h:10106

constexpr uint32_t A7XX_SP_PS_2D_SRC_PITCH_PITCH(uint32_t bytes) {
    return field(bytes, A7XX_SP_PS_2D_SRC_PITCH_PITCH__SHIFT, A7XX_SP_PS_2D_SRC_PITCH_PITCH__MASK);
}
constexpr uint32_t A7XX_SP_PS_2D_SRC_FLAGS_PITCH(uint32_t bytes) {
    return field(bytes >> A7XX_SP_PS_2D_SRC_FLAGS_PITCH__SCALE, A7XX_SP_PS_2D_SRC_FLAGS_PITCH__SHIFT,
                 A7XX_SP_PS_2D_SRC_FLAGS_PITCH__MASK);
}
constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_START_OFFSET_TEXELS(uint32_t texels) {
    return field(texels, A7XX_TPL1_2D_SRC_CNTL_START_OFFSET_TEXELS__SHIFT, A7XX_TPL1_2D_SRC_CNTL_START_OFFSET_TEXELS__MASK);
}
constexpr uint32_t A7XX_TPL1_2D_SRC_CNTL_TYPE(a6xx_tex_type v) {
    return field(v, A7XX_TPL1_2D_SRC_CNTL_TYPE__SHIFT, A7XX_TPL1_2D_SRC_CNTL_TYPE__MASK);
}
constexpr uint32_t a7xxTpl12dSrcCntl(a6xx_tex_type type = A6XX_TEX_2D, bool rawCopy = false, uint32_t startOffsetTexels = 0) {
    return (rawCopy ? A7XX_TPL1_2D_SRC_CNTL_RAW_COPY : 0u) |
           A7XX_TPL1_2D_SRC_CNTL_START_OFFSET_TEXELS(startOffsetTexels) |
           A7XX_TPL1_2D_SRC_CNTL_TYPE(type);
}

// --- A7xx sysmem 3D render pipeline registers (a6xx.xml.h, tu_cmd_buffer.cc, tu_shader.cc, tu_pipeline.cc) --------------

// Static CCU mode register (0x8e07, split from dynamic offsets/sizes which moved to RB_CCU_CNTL2 at 0x88e5)
enum a7xx_ccu_concurrent_resolve_mode : uint32_t {
    CONCURRENT_RESOLVE_MODE_DISABLED = 0,                                             // a6xx.xml.h:2273
    CONCURRENT_RESOLVE_MODE_1 = 1,                                                    // a6xx.xml.h:2274
    CONCURRENT_RESOLVE_MODE_2 = 2,                                                    // a6xx.xml.h:2275
};

enum a7xx_ccu_concurrent_unresolve_mode : uint32_t {
    CONCURRENT_UNRESOLVE_MODE_DISABLED = 0,                                           // a6xx.xml.h:2279
    CONCURRENT_UNRESOLVE_MODE_PARTIAL = 1,                                            // a6xx.xml.h:2280
    CONCURRENT_UNRESOLVE_MODE_FULL = 3,                                               // a6xx.xml.h:2281
};

enum a7xx_blit_clear_mode : uint32_t {
    CLEAR_MODE_SYSMEM = 0,                                                            // a6xx.xml.h:2261
    CLEAR_MODE_GMEM = 1,                                                              // a6xx.xml.h:2262
};

inline constexpr uint32_t REG_A7XX_RB_CCU_CNTL = 0x8e07;                              // a6xx.xml.h:6763
inline constexpr uint32_t A7XX_RB_CCU_CNTL_GMEM_FAST_CLEAR_DISABLE = 0x00000001;      // a6xx.xml.h:6764
inline constexpr uint32_t A7XX_RB_CCU_CNTL_CONCURRENT_RESOLVE_MODE__MASK = 0x0000000c;    // a6xx.xml.h:6765
inline constexpr uint32_t A7XX_RB_CCU_CNTL_CONCURRENT_RESOLVE_MODE__SHIFT = 2;            // a6xx.xml.h:6766
inline constexpr uint32_t A7XX_RB_CCU_CNTL_CONCURRENT_UNRESOLVE_MODE__MASK = 0x00000060;  // a6xx.xml.h:6771
inline constexpr uint32_t A7XX_RB_CCU_CNTL_CONCURRENT_UNRESOLVE_MODE__SHIFT = 5;          // a6xx.xml.h:6772
constexpr uint32_t A7XX_RB_CCU_CNTL_CONCURRENT_RESOLVE_MODE(a7xx_ccu_concurrent_resolve_mode v) {
    return field(v, A7XX_RB_CCU_CNTL_CONCURRENT_RESOLVE_MODE__SHIFT, A7XX_RB_CCU_CNTL_CONCURRENT_RESOLVE_MODE__MASK);
}
constexpr uint32_t A7XX_RB_CCU_CNTL_CONCURRENT_UNRESOLVE_MODE(a7xx_ccu_concurrent_unresolve_mode v) {
    return field(v, A7XX_RB_CCU_CNTL_CONCURRENT_UNRESOLVE_MODE__SHIFT, A7XX_RB_CCU_CNTL_CONCURRENT_UNRESOLVE_MODE__MASK);
}

inline constexpr uint32_t REG_A7XX_RB_CCU_CNTL2 = 0x88e5;                             // a6xx.xml.h:6418
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET_HI__MASK = 0x00000001;       // a6xx.xml.h:6419
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET_HI__SHIFT = 0;               // a6xx.xml.h:6420
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET_HI__MASK = 0x00000004;       // a6xx.xml.h:6425
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET_HI__SHIFT = 2;               // a6xx.xml.h:6426
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_CACHE_SIZE__MASK = 0x00000c00;      // a6xx.xml.h:6431
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_CACHE_SIZE__SHIFT = 10;             // a6xx.xml.h:6432
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET__MASK = 0x001ff000;          // a6xx.xml.h:6437
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET__SHIFT = 12;                 // a6xx.xml.h:6438
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET__SCALE = 12;                 // a6xx.xml.h:6439 >> 12
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_CACHE_SIZE__MASK = 0x00600000;      // a6xx.xml.h:6444
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_CACHE_SIZE__SHIFT = 21;             // a6xx.xml.h:6445
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET__MASK = 0xff800000;          // a6xx.xml.h:6450
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET__SHIFT = 23;                 // a6xx.xml.h:6451
inline constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET__SCALE = 12;                 // a6xx.xml.h:6452 >> 12
constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET_HI(uint32_t v) {
    return field(v, A7XX_RB_CCU_CNTL2_DEPTH_OFFSET_HI__SHIFT, A7XX_RB_CCU_CNTL2_DEPTH_OFFSET_HI__MASK);
}
constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET_HI(uint32_t v) {
    return field(v, A7XX_RB_CCU_CNTL2_COLOR_OFFSET_HI__SHIFT, A7XX_RB_CCU_CNTL2_COLOR_OFFSET_HI__MASK);
}
constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_CACHE_SIZE(a6xx_ccu_cache_size v) {
    return field(v, A7XX_RB_CCU_CNTL2_DEPTH_CACHE_SIZE__SHIFT, A7XX_RB_CCU_CNTL2_DEPTH_CACHE_SIZE__MASK);
}
constexpr uint32_t A7XX_RB_CCU_CNTL2_DEPTH_OFFSET(uint32_t bytes) {
    return field(bytes >> A7XX_RB_CCU_CNTL2_DEPTH_OFFSET__SCALE, A7XX_RB_CCU_CNTL2_DEPTH_OFFSET__SHIFT,
                 A7XX_RB_CCU_CNTL2_DEPTH_OFFSET__MASK);
}
constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_CACHE_SIZE(a6xx_ccu_cache_size v) {
    return field(v, A7XX_RB_CCU_CNTL2_COLOR_CACHE_SIZE__SHIFT, A7XX_RB_CCU_CNTL2_COLOR_CACHE_SIZE__MASK);
}
constexpr uint32_t A7XX_RB_CCU_CNTL2_COLOR_OFFSET(uint32_t bytes) {
    return field(bytes >> A7XX_RB_CCU_CNTL2_COLOR_OFFSET__SCALE, A7XX_RB_CCU_CNTL2_COLOR_OFFSET__SHIFT,
                 A7XX_RB_CCU_CNTL2_COLOR_OFFSET__MASK);
}

// RB_BIN_CONTROL / RB_RENDER_CNTL / GRAS_SU_RENDER_CNTL / RB_BLIT_CLEAR_MODE / sysmem mode registers
inline constexpr uint32_t REG_A7XX_RB_BIN_CONTROL = 0x8800;                           // a6xx.xml.h:5295  no BUFFERS_LOCATION field on A7xx
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_BINW__MASK = 0x0000003f;                // a6xx.xml.h:5296
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_BINW__SHIFT = 0;                        // a6xx.xml.h:5297
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_BINW__SCALE = 5;                        // a6xx.xml.h:5298 >> 5
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_BINH__MASK = 0x00007f00;                // a6xx.xml.h:5303
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_BINH__SHIFT = 8;                        // a6xx.xml.h:5304
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_BINH__SCALE = 4;                        // a6xx.xml.h:5305 >> 4
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_RENDER_MODE__MASK = 0x001c0000;         // a6xx.xml.h:5310
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_RENDER_MODE__SHIFT = 18;                // a6xx.xml.h:5311
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_FORCE_LRZ_WRITE_DIS = 0x00200000;       // a6xx.xml.h:5316
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_LRZ_FEEDBACK_ZMODE_MASK__MASK = 0x07000000;   // a6xx.xml.h:5317
inline constexpr uint32_t A7XX_RB_BIN_CONTROL_LRZ_FEEDBACK_ZMODE_MASK__SHIFT = 24;    // a6xx.xml.h:5318

inline constexpr uint32_t REG_A7XX_RB_RENDER_CNTL = 0x8801;                           // a6xx.xml.h:5363
inline constexpr uint32_t A7XX_RB_RENDER_CNTL_EARLYVIZOUTEN = 0x00000040;             // a6xx.xml.h:5364
inline constexpr uint32_t A7XX_RB_RENDER_CNTL_BINNING = 0x00000080;                   // a6xx.xml.h:5365
inline constexpr uint32_t REG_A7XX_GRAS_SU_RENDER_CNTL = 0x8116;                      // a6xx.xml.h:5382
inline constexpr uint32_t A7XX_GRAS_SU_RENDER_CNTL_BINNING = 0x00000080;              // a6xx.xml.h:5383
inline constexpr uint32_t REG_A7XX_RB_UNKNOWN_8812 = 0x8812;                          // a6xx.xml.h:5682  0x3ff = all buffers in sysmem
inline constexpr uint32_t REG_A7XX_RB_BLIT_CLEAR_MODE = 0x88e4;                       // a6xx.xml.h:6409
inline constexpr uint32_t A7XX_RB_BLIT_CLEAR_MODE_CLEAR_MODE__MASK = 0x00000001;      // a6xx.xml.h:6410
inline constexpr uint32_t A7XX_RB_BLIT_CLEAR_MODE_CLEAR_MODE__SHIFT = 0;              // a6xx.xml.h:6411
inline constexpr uint32_t REG_A7XX_RB_UNKNOWN_8E06 = 0x8e06;                          // a6xx.xml.h:6717  0x02080000 (A730/A740), 0x02082000 (A750)
inline constexpr uint32_t REG_A7XX_RB_UNKNOWN_8E09 = 0x8e09;                          // a6xx.xml.h:6804  4 in tu6_init_hw

// Per-attachment lossless UBWC & tile mode bits on A7xx (moved out of RB_RENDER_CNTL)
inline constexpr uint32_t A7XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN = 0x00000800;           // a6xx.xml.h:5801
inline constexpr uint32_t REG_A7XX_RB_DEPTH_BUFFER_INFO = 0x8872;                     // a6xx.xml.h:5950
inline constexpr uint32_t A7XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT__MASK = 0x00000007;  // a6xx.xml.h:5951
inline constexpr uint32_t A7XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT__SHIFT = 0;          // a6xx.xml.h:5952
inline constexpr uint32_t A7XX_RB_DEPTH_BUFFER_INFO_TILEMODE__MASK = 0x00000060;      // a6xx.xml.h:5963
inline constexpr uint32_t A7XX_RB_DEPTH_BUFFER_INFO_TILEMODE__SHIFT = 5;              // a6xx.xml.h:5964
inline constexpr uint32_t A7XX_RB_DEPTH_BUFFER_INFO_LOSSLESSCOMPEN = 0x00000080;      // a6xx.xml.h:5969
inline constexpr uint32_t REG_A7XX_RB_STENCIL_INFO = 0x8881;                          // a6xx.xml.h:6079
inline constexpr uint32_t A7XX_RB_STENCIL_INFO_SEPARATE_STENCIL = 0x00000001;         // a6xx.xml.h:6080
inline constexpr uint32_t A7XX_RB_STENCIL_INFO_TILEMODE__MASK = 0x0000000c;           // a6xx.xml.h:6082
inline constexpr uint32_t A7XX_RB_STENCIL_INFO_TILEMODE__SHIFT = 2;                   // a6xx.xml.h:6083

// GRAS / VPC / PC additions & relocations on A7xx
inline constexpr uint32_t REG_A7XX_GRAS_UNKNOWN_8007 = 0x8007;                        // a6xx.xml.h:4347
inline constexpr uint32_t REG_A7XX_GRAS_FSR_CONFIG = 0x80f4;                          // a6xx.xml.h:4889
inline constexpr uint32_t REG_A7XX_GRAS_LRZ_CNTL2 = 0x810b;                           // a6xx.xml.h:5054
inline constexpr uint32_t REG_A7XX_GRAS_LRZ_DEPTH_BUFFER_INFO = 0x8113;               // a6xx.xml.h:5071

inline constexpr uint32_t REG_A7XX_PC_RASTER_CNTL = 0x9107;                           // a6xx.xml.h:7551  moved from A6XX 0x9980
inline constexpr uint32_t A7XX_PC_RASTER_CNTL_STREAM__MASK = 0x00000003;              // a6xx.xml.h:7552
inline constexpr uint32_t A7XX_PC_RASTER_CNTL_STREAM__SHIFT = 0;                      // a6xx.xml.h:7553
inline constexpr uint32_t A7XX_PC_RASTER_CNTL_DISCARD = 0x00000004;                   // a6xx.xml.h:7558
inline constexpr uint32_t REG_A7XX_PC_RASTER_CNTL_V2 = 0x9317;                        // a6xx.xml.h:7561
inline constexpr uint32_t A7XX_PC_RASTER_CNTL_V2_STREAM__MASK = 0x00000003;           // a6xx.xml.h:7562
inline constexpr uint32_t A7XX_PC_RASTER_CNTL_V2_STREAM__SHIFT = 0;                   // a6xx.xml.h:7563
inline constexpr uint32_t A7XX_PC_RASTER_CNTL_V2_DISCARD = 0x00000004;                // a6xx.xml.h:7568

inline constexpr uint32_t REG_A7XX_VPC_PRIMITIVE_CNTL_0 = 0x9109;                     // a6xx.xml.h:7108
inline constexpr uint32_t A7XX_VPC_PRIMITIVE_CNTL_0_PRIMITIVE_RESTART = 0x00000001;   // a6xx.xml.h:7109
inline constexpr uint32_t A7XX_VPC_PRIMITIVE_CNTL_0_PROVOKING_VTX_LAST = 0x00000002;  // a6xx.xml.h:7110
inline constexpr uint32_t A7XX_VPC_PRIMITIVE_CNTL_0_D3D_VERTEX_ORDERING = 0x00000004; // a6xx.xml.h:7111
inline constexpr uint32_t A7XX_VPC_PRIMITIVE_CNTL_0_UNK3 = 0x00000008;                // a6xx.xml.h:7112
inline constexpr uint32_t REG_A7XX_VPC_MULTIVIEW_MASK = 0x910b;                       // a6xx.xml.h:7138
inline constexpr uint32_t REG_A7XX_VPC_MULTIVIEW_CNTL = 0x910c;                       // a6xx.xml.h:7141
inline constexpr uint32_t REG_A7XX_VPC_POLYGON_MODE2 = 0x9307;                        // a6xx.xml.h:7381
inline constexpr uint32_t A7XX_VPC_POLYGON_MODE2_MODE__MASK = 0x00000003;             // a6xx.xml.h:7382
inline constexpr uint32_t A7XX_VPC_POLYGON_MODE2_MODE__SHIFT = 0;                     // a6xx.xml.h:7383
inline constexpr uint32_t REG_A7XX_VPC_ATTR_BUF_SIZE_GMEM = 0x9308;                   // a6xx.xml.h:7390  A750 (gen3 has_gmem_vpc_attr_buf)
inline constexpr uint32_t REG_A7XX_VPC_ATTR_BUF_BASE_GMEM = 0x9309;                   // a6xx.xml.h:7399  A750
inline constexpr uint32_t REG_A7XX_PC_POLYGON_MODE = 0x9809;                          // a6xx.xml.h:7532  moved from A6XX 0x9981
inline constexpr uint32_t A7XX_PC_POLYGON_MODE_MODE__MASK = 0x00000003;               // a6xx.xml.h:7533
inline constexpr uint32_t A7XX_PC_POLYGON_MODE_MODE__SHIFT = 0;                       // a6xx.xml.h:7534
inline constexpr uint32_t REG_A7XX_PC_ATTR_BUF_SIZE_GMEM = 0x9b09;                    // a6xx.xml.h:7408  A750

// Relocated HLSQ graphics stage controls & SP 3D registers (all in SP address range, zero 0xb800..0xbfff)
inline constexpr uint32_t REG_A7XX_HLSQ_VS_CNTL = 0xa827;                             // a6xx.xml.h:10246
inline constexpr uint32_t REG_A7XX_HLSQ_HS_CNTL = 0xa83f;                             // a6xx.xml.h:10258
inline constexpr uint32_t REG_A7XX_HLSQ_DS_CNTL = 0xa867;                             // a6xx.xml.h:10270
inline constexpr uint32_t REG_A7XX_HLSQ_GS_CNTL = 0xa898;                             // a6xx.xml.h:10282

inline constexpr uint32_t REG_A7XX_HLSQ_FS_UNKNOWN_A9AA = 0xa9aa;                     // a6xx.xml.h:10294
inline constexpr uint32_t REG_A7XX_SP_DITHER_CNTL = 0xa9ac;                           // a6xx.xml.h:10298
inline constexpr uint32_t REG_A7XX_SP_FSR_CONFIG = 0xa9ad;                            // a6xx.xml.h:10349
inline constexpr uint32_t REG_A7XX_HLSQ_UNKNOWN_A9AE = 0xa9ae;                        // a6xx.xml.h:10355
inline constexpr uint32_t A7XX_HLSQ_UNKNOWN_A9AE_SYSVAL_REGS_COUNT__MASK = 0x000000ff;  // a6xx.xml.h:10356
inline constexpr uint32_t A7XX_HLSQ_UNKNOWN_A9AE_SYSVAL_REGS_COUNT__SHIFT = 0;        // a6xx.xml.h:10357
inline constexpr uint32_t A7XX_HLSQ_UNKNOWN_A9AE_UNK8 = 0x00000100;                   // a6xx.xml.h:10362
inline constexpr uint32_t A7XX_HLSQ_UNKNOWN_A9AE_UNK9 = 0x00000200;                   // a6xx.xml.h:10363
inline constexpr uint32_t REG_A7XX_SP_PS_ALIASED_COMPONENTS_CONTROL = 0xaa02;         // a6xx.xml.h:9372
inline constexpr uint32_t REG_A7XX_SP_PS_ALIASED_COMPONENTS = 0xaa03;                 // a6xx.xml.h:9376
inline constexpr uint32_t REG_A7XX_SP_WINDOW_OFFSET = 0xab21;                         // a6xx.xml.h:10113

// A7XX_SP_FS_PREFETCH_CMD (0xa99f + i, DIFFERENT shifts from A6XX; SP_FS_PREFETCH_CNTL_CONSTSLOTID* live in a6xx_render_regs.hpp)
inline constexpr uint32_t REG_A7XX_SP_FS_PREFETCH = 0xa99f;                           // a6xx.xml.h:9030
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_SRC__MASK = 0x0000007f;             // a6xx.xml.h:9033
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_SRC__SHIFT = 0;                     // a6xx.xml.h:9034
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_SAMP_ID__MASK = 0x00000380;         // a6xx.xml.h:9039  3 bits (A6xx was 4)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_SAMP_ID__SHIFT = 7;                 // a6xx.xml.h:9040
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_TEX_ID__MASK = 0x00001c00;          // a6xx.xml.h:9045  3 bits at 10 (A6xx was 5 at 11)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_TEX_ID__SHIFT = 10;                 // a6xx.xml.h:9046
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_DST__MASK = 0x0007e000;             // a6xx.xml.h:9051  shift 13 (A6xx was 16)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_DST__SHIFT = 13;                    // a6xx.xml.h:9052
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_WRMASK__MASK = 0x00780000;          // a6xx.xml.h:9057  shift 19 (A6xx was 22)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_WRMASK__SHIFT = 19;                 // a6xx.xml.h:9058
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_HALF = 0x00800000;                  // a6xx.xml.h:9063  bit 23 (A6xx was 26)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_BINDLESS = 0x02000000;              // a6xx.xml.h:9064  bit 25 (A6xx was 28)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_CMD__MASK = 0x3c000000;             // a6xx.xml.h:9065  4 bits at 26 (A6xx was 3 at 29)
inline constexpr uint32_t A7XX_SP_FS_PREFETCH_CMD_CMD__SHIFT = 26;                    // a6xx.xml.h:9066

// TPL1 / SP static init registers on A7xx
inline constexpr uint32_t REG_A7XX_TPL1_BICUBIC_WEIGHTS_TABLE_0 = 0xb608;             // a6xx.xml.h:10179
inline constexpr uint32_t REG_A7XX_TPL1_BICUBIC_WEIGHTS_TABLE_4 = 0xb60c;             // a6xx.xml.h:10191
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE06 = 0xae06;                          // a6xx.xml.h:9575
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE08 = 0xae08;                          // a6xx.xml.h:9578
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE09 = 0xae09;                          // a6xx.xml.h:9581
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE0A = 0xae0a;                          // a6xx.xml.h:9584
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE6A = 0xae6a;                          // a6xx.xml.h:9600
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE6B = 0xae6b;                          // a6xx.xml.h:9603
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE6C = 0xae6c;                          // a6xx.xml.h:9606
inline constexpr uint32_t REG_A7XX_SP_READ_SEL = 0xae6d;                              // a6xx.xml.h:9609
inline constexpr uint32_t REG_A7XX_SP_UNKNOWN_AE73 = 0xae73;                          // a6xx.xml.h:9645

// --- A7xx 3D sysmem state word helpers (tu_cmd_buffer.cc, tu_shader.cc, tu_pipeline.cc) ----------------------------------

inline constexpr uint32_t kA7xxVpcAttrBufSizeBypass = 131072;                         // not-in-headers: A750 sysmem VPC/PC attr buf size (128 KiB)

constexpr uint32_t a7xxRbCcuCntl(const ChipInfo& c) {
    return (c.hasGmemFastClear ? 0u : A7XX_RB_CCU_CNTL_GMEM_FAST_CLEAR_DISABLE) |
           A7XX_RB_CCU_CNTL_CONCURRENT_RESOLVE_MODE(CONCURRENT_RESOLVE_MODE_2) |
           A7XX_RB_CCU_CNTL_CONCURRENT_UNRESOLVE_MODE(CONCURRENT_UNRESOLVE_MODE_FULL);
}

constexpr uint32_t a7xxRbCcuCntl2Sysmem(const ChipInfo& c) {
    const uint32_t colorOffset = c.numCcu * c.sysmemPerCcuDepthCacheSize;
    return A7XX_RB_CCU_CNTL2_DEPTH_OFFSET_HI(0) |
           A7XX_RB_CCU_CNTL2_COLOR_OFFSET_HI(colorOffset >> 21) |
           A7XX_RB_CCU_CNTL2_DEPTH_CACHE_SIZE(CCU_CACHE_SIZE_FULL) |
           A7XX_RB_CCU_CNTL2_DEPTH_OFFSET(0) |
           A7XX_RB_CCU_CNTL2_COLOR_CACHE_SIZE(CCU_CACHE_SIZE_FULL) |
           A7XX_RB_CCU_CNTL2_COLOR_OFFSET(colorOffset & 0x1fffffu);
}

constexpr bool a7xxHasGmemVpcAttrBuf(const ChipInfo& c) {
    return isA7xx(c) && c.gen >= 3u;  // A750 (a7xx gen3)
}

constexpr uint32_t a7xxVpcAttrBufOffsetBypass(const ChipInfo& c) {
    return c.numCcu * (c.sysmemPerCcuDepthCacheSize + c.sysmemPerCcuColorCacheSize);
}

constexpr uint32_t a7xxRbUnknown8e06(const ChipInfo& c) {
    return a7xxHasGmemVpcAttrBuf(c) ? 0x02082000u : 0x02080000u;
}

constexpr uint32_t a7xxBinControlSysmem(bool lrzFeedback) {
    return field(uint32_t(RENDERING_PASS), A7XX_RB_BIN_CONTROL_RENDER_MODE__SHIFT, A7XX_RB_BIN_CONTROL_RENDER_MODE__MASK) |
           field(uint32_t(lrzFeedback ? LRZ_FEEDBACK_EARLY_Z_OR_EARLY_LRZ_LATE_Z : LRZ_FEEDBACK_NONE),
                 A7XX_RB_BIN_CONTROL_LRZ_FEEDBACK_ZMODE_MASK__SHIFT, A7XX_RB_BIN_CONTROL_LRZ_FEEDBACK_ZMODE_MASK__MASK);
}

constexpr uint32_t a7xxRbMrtBufInfo(a6xx_format fmt, a6xx_tile_mode tile, a3xx_color_swap swap, bool ubwc = false) {
    return rbMrtBufInfo(fmt, tile, swap) | (ubwc ? A7XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN : 0u);
}

constexpr uint32_t a7xxRbDepthBufferInfo(a6xx_depth_format fmt, a6xx_tile_mode tile = TILE6_LINEAR, bool ubwc = false) {
    return field(uint32_t(fmt), A7XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT__SHIFT, A7XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT__MASK) |
           field(uint32_t(tile), A7XX_RB_DEPTH_BUFFER_INFO_TILEMODE__SHIFT, A7XX_RB_DEPTH_BUFFER_INFO_TILEMODE__MASK) |
           (ubwc ? A7XX_RB_DEPTH_BUFFER_INFO_LOSSLESSCOMPEN : 0u);
}

constexpr uint32_t a7xxRbStencilInfo(bool separateStencil, a6xx_tile_mode tile = TILE6_LINEAR) {
    return (separateStencil ? A7XX_RB_STENCIL_INFO_SEPARATE_STENCIL : 0u) |
           field(uint32_t(tile), A7XX_RB_STENCIL_INFO_TILEMODE__SHIFT, A7XX_RB_STENCIL_INFO_TILEMODE__MASK);
}

constexpr uint32_t a7xxSpFsPrefetchCntl(uint32_t count, bool ijWriteDisable, bool endOfQuad = false) {
    return spFsPrefetchCntl(count, ijWriteDisable, endOfQuad) |
           field(0x1ffu, A6XX_SP_FS_PREFETCH_CNTL_CONSTSLOTID__SHIFT, A6XX_SP_FS_PREFETCH_CNTL_CONSTSLOTID__MASK) |
           field(0x1ffu, A6XX_SP_FS_PREFETCH_CNTL_CONSTSLOTID4COORD__SHIFT, A6XX_SP_FS_PREFETCH_CNTL_CONSTSLOTID4COORD__MASK);
}

constexpr uint32_t a7xxSpFsPrefetchCmd(uint32_t src, uint32_t sampId, uint32_t texId, uint32_t dst, uint32_t wrmask,
                                       bool half, bool bindless, uint32_t cmd) {
    return field(src, A7XX_SP_FS_PREFETCH_CMD_SRC__SHIFT, A7XX_SP_FS_PREFETCH_CMD_SRC__MASK) |
           field(sampId, A7XX_SP_FS_PREFETCH_CMD_SAMP_ID__SHIFT, A7XX_SP_FS_PREFETCH_CMD_SAMP_ID__MASK) |
           field(texId, A7XX_SP_FS_PREFETCH_CMD_TEX_ID__SHIFT, A7XX_SP_FS_PREFETCH_CMD_TEX_ID__MASK) |
           field(dst, A7XX_SP_FS_PREFETCH_CMD_DST__SHIFT, A7XX_SP_FS_PREFETCH_CMD_DST__MASK) |
           field(wrmask, A7XX_SP_FS_PREFETCH_CMD_WRMASK__SHIFT, A7XX_SP_FS_PREFETCH_CMD_WRMASK__MASK) |
           (half ? A7XX_SP_FS_PREFETCH_CMD_HALF : 0u) |
           (bindless ? A7XX_SP_FS_PREFETCH_CMD_BINDLESS : 0u) |
           field(cmd, A7XX_SP_FS_PREFETCH_CMD_CMD__SHIFT, A7XX_SP_FS_PREFETCH_CMD_CMD__MASK);
}

constexpr uint32_t a7xxHlsqUnknownA9ae(uint32_t sysvalRegsCount) {
    return field(sysvalRegsCount, A7XX_HLSQ_UNKNOWN_A9AE_SYSVAL_REGS_COUNT__SHIFT,
                 A7XX_HLSQ_UNKNOWN_A9AE_SYSVAL_REGS_COUNT__MASK) |
           A7XX_HLSQ_UNKNOWN_A9AE_UNK8 | A7XX_HLSQ_UNKNOWN_A9AE_UNK9;
}

constexpr uint32_t a7xxVpcPolygonMode2(a6xx_polygon_mode mode) {
    return field(uint32_t(mode), A7XX_VPC_POLYGON_MODE2_MODE__SHIFT, A7XX_VPC_POLYGON_MODE2_MODE__MASK);
}

constexpr uint32_t a7xxPcPolygonMode(a6xx_polygon_mode mode) {
    return field(uint32_t(mode), A7XX_PC_POLYGON_MODE_MODE__SHIFT, A7XX_PC_POLYGON_MODE_MODE__MASK);
}

constexpr uint32_t a7xxPcRasterCntl(uint32_t stream = 0, bool discard = false) {
    return field(stream, A7XX_PC_RASTER_CNTL_STREAM__SHIFT, A7XX_PC_RASTER_CNTL_STREAM__MASK) |
           (discard ? A7XX_PC_RASTER_CNTL_DISCARD : 0u);
}

constexpr uint32_t a7xxRbBlitClearMode(a7xx_blit_clear_mode mode) {
    return field(uint32_t(mode), A7XX_RB_BLIT_CLEAR_MODE_CLEAR_MODE__SHIFT, A7XX_RB_BLIT_CLEAR_MODE_CLEAR_MODE__MASK);
}

}  // namespace hakios::metal::a6xx

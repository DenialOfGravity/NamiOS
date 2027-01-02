// Adreno A7xx (A730 / A740 / A750) PM4 packet fields and SP/HLSQ compute registers (SYS-77 Stage 3C).
// SPDX-License-Identifier: MIT
//
// Grounded directly in upstream Mesa 25.0.7 generated register headers (a6xx.xml.h, adreno_pm4.xml.h) and
// validated by metal/tools/check-a6xx.py. On Adreno 7xx the A6xx HLSQ block (0xb800..0xbfff) was merged into SP
// (0xa9xx / 0xabxx): Mesa 25.0.7 retains the REG_A7XX_HLSQ_* names in a6xx.xml for those relocated SP registers,
// while legacy A6xx 0xb800..0xbfff offsets must never be written on A7xx.
#pragma once

#include <cstdint>

#include "hakios-metal/a6xx_enums.hpp"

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

}  // namespace hakios::metal::a6xx

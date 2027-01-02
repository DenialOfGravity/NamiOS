/*
 * 0994: kdebug events for the frame tracer (phone/tools/sweettrace.c records them,
 * tools-claude/sweet-trace.py reads them). Class DBG_DRIVERS (6), subclass 0xF5:
 * debugid 0x06F5_0000 | code << 2 | DBG_FUNC_START (1) / END (2).
 *
 * Portable-safe (SYS-82): uses public BSDKernel.exports `kdebug_enable` and
 * `kernel_debug()` directly when compiled in portable kexts without XNU_KERNEL_PRIVATE.
 */
#ifndef SWEET_TRACE_H
#define SWEET_TRACE_H

#include <stdint.h>
#include <sys/kdebug.h>

#define SWEET_TRACE_SUBCLASS    0xF5
#define SWT_VSYNC               0x01
#define SWT_VSYNC_SEND          0x02
#define SWT_NOTIFY              0x03
#define SWT_IOMFB_SEL           0x04
#define SWT_SWAP                0x05
#define SWT_PRESENT             0x06
#define SWT_SHOWN               0x07
#define SWT_SWAPDONE            0x08
#define SWT_SCAN_SWAP           0x09
#define SWT_SCAN_FLIP           0x0a
#define SWT_SCAN_LATCH          0x0b
#define SWT_SCAN_BP             0x0c
#define SWT_GPU_SUBMIT          0x10
#define SWT_GPU_DONE            0x11
#define SWT_GPU_WAIT            0x12
#define SWT_GPU_CAL             0x13
#define SWT_GPU_GATE            0x14
#define SWT_ACCEL_SEL           0x15
#define SWT_GPU_IRQ             0x16    /* 0999 */
#define SWT_TOUCH               0x20
#define SWT_MOTION              0x21    /* GPU-28 */

#define SWEET_TRACE_ID(code)    KDBG_CODE(DBG_DRIVERS, SWEET_TRACE_SUBCLASS, code)

#if defined(XNU_KERNEL_PRIVATE)
#define SWEET_TRACE_ON()        __improbable(kdebug_enable != 0)
#define SWEET_TRACE(code, a, b, c, d) \
	KERNEL_DEBUG_CONSTANT(SWEET_TRACE_ID(code) | DBG_FUNC_NONE, a, b, c, d, 0)
#define SWEET_TRACE_START(code, a, b, c, d) \
	KERNEL_DEBUG_CONSTANT(SWEET_TRACE_ID(code) | DBG_FUNC_START, a, b, c, d, 0)
#define SWEET_TRACE_END(code, a, b, c, d) \
	KERNEL_DEBUG_CONSTANT(SWEET_TRACE_ID(code) | DBG_FUNC_END, a, b, c, d, 0)
#else
#ifdef __cplusplus
extern "C" {
#endif
extern unsigned int kdebug_enable;
extern void kernel_debug(uint32_t debugid, uintptr_t arg1, uintptr_t arg2,
    uintptr_t arg3, uintptr_t arg4, uintptr_t arg5);
#ifdef __cplusplus
}
#endif
#define SWEET_TRACE_ON()        __builtin_expect(!!(kdebug_enable != 0u), 0)
#define NAMI_KDBG_EMIT(id, a, b, c, d) do { \
	if (__builtin_expect(!!(kdebug_enable != 0u), 0)) { \
		kernel_debug((uint32_t)(id), (uintptr_t)(a), (uintptr_t)(b), \
		    (uintptr_t)(c), (uintptr_t)(d), 0); \
	} \
} while (0)
#define SWEET_TRACE(code, a, b, c, d) \
	NAMI_KDBG_EMIT(SWEET_TRACE_ID(code) | DBG_FUNC_NONE, a, b, c, d)
#define SWEET_TRACE_START(code, a, b, c, d) \
	NAMI_KDBG_EMIT(SWEET_TRACE_ID(code) | DBG_FUNC_START, a, b, c, d)
#define SWEET_TRACE_END(code, a, b, c, d) \
	NAMI_KDBG_EMIT(SWEET_TRACE_ID(code) | DBG_FUNC_END, a, b, c, d)
#endif

#endif /* SWEET_TRACE_H */

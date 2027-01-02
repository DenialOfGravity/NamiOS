/*
 * sweet_gpu_internal.h — kernel-internal declarations shared across sweet_gpu*.c (GPU-38).
 */
#ifndef _SWEET_GPU_INTERNAL_H_
#define _SWEET_GPU_INTERNAL_H_

#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <kern/thread.h>
#include <sys/sysctl.h>
#include "nami_kpi.h"
#include "nami_a6xx.h"

extern struct a6_gpu sweet_gpu_dev;
extern volatile bool sweet_gpu_is_ready;
extern nami_kpi_mtx_t sweet_gpu_lock;
void nami_gpu_perf_register_sysctls(void);
void sweet_gbud_init_locks(void);

bool sweet_gpu_in_pool(uint64_t pa, size_t len);
void sweet_gpu_ensure_awake_locked(void);
void gpuperf_program_locked(const char *why);
void gpuhang_dump_locked(const char *why);
uint64_t sweet_gpu_recoveries(void);

/* Shared pace/trace sysctl globals */
extern int sweet_fb_early_retire;
extern uint32_t sweet_pace_trace;
extern uint32_t sweet_touch_trace;

#endif /* ARM64_BOARD_CONFIG_NAMI */
#endif /* _SWEET_GPU_INTERNAL_H_ */

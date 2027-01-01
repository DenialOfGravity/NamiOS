/* Shared C/C++ interface. Init once, on first PMIC consumer. */
#ifndef SWEET_BATTERY_SPMI_H
#define SWEET_BATTERY_SPMI_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Peripheral access permissions registered by PMIC drivers at attach time (SYS-14). */
#define NAMI_SPMI_PERM_READ        0x01u
#define NAMI_SPMI_PERM_WRITE       0x02u /* gated by sweet_spmi_write_enabled() */
#define NAMI_SPMI_PERM_WRITE_QUIET 0x04u /* always-on quiet write (gauge/ADC5/etc.) */

int sweet_spmi_init(void);
/*
 * Register an inclusive 16-bit SPMI register range (periph<<8 | offset) on `sid`
 * owned by a peripheral driver. Safe to call before or after sweet_spmi_init().
 * Returns 0 on success, -1 if invalid or registry is full.
 */
int nami_spmi_register_range(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms);
/* Thread context only; 0 success, -1 failure; *out unchanged on failure. */
int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
/*
 * One-byte write through this EE's APID channel, ONLY when sweet_spmi_write_enabled()
 * is true and (sid, addr) is registered with NAMI_SPMI_PERM_WRITE.
 * Thread context. 0 = written and read back equal, -1 refused/failed, -2 read back differs.
 */
int sweet_spmi_write(unsigned sid, unsigned addr, uint8_t val);
int sweet_spmi_write_enabled(void);
/* Quiet one-byte write (no read back) to a range registered with NAMI_SPMI_PERM_WRITE_QUIET. */
int nami_spmi_write_quiet(unsigned sid, unsigned addr, uint8_t val);
void sweet_spmi_write_runtime(int on);       /* 1123: nami.power.chg */
/*
 * 1062: one lock for every SPMI transaction of every sweet driver (keys, torch, camera GPIOs, haptic,
 * CS35L41 GPIOs, battery/charger/thermal/RTC here): command, status and data of one transfer can no
 * longer interleave with another driver's. sweet_spmi_bus_lock() returns whether it took the lock
 * (boot-arg sweetspmilock=0 or sysctl nami.power.spmi_lock=0: no lock, the old behaviour); pass that
 * to sweet_spmi_bus_unlock(). Thread context only (a mutex; the transfers spin up to 1 ms).
 */
int sweet_spmi_bus_lock(void);
void sweet_spmi_bus_unlock(int held);
/* Intra-QcomSoC PON helpers for nami_qcom_platform.c (SYS-79e). */
int sweet_pon_set_reboot_reason(uint8_t reason);
int sweet_pon_set_ps_hold_shutdown(void);
#ifdef __cplusplus
}
#endif
#endif

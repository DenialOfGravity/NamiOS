/*
 * redfin (Pixel 5) vibration motor: TI DRV2624 (LRA, open loop) at I2C 0x5a on GENI SE9
 * (QUPv3 wrapper 1 SE3, 0x0098c000), enable/reset line PM7250B GPIO1.
 *
 * Sources: lito-redfin-haptics.dtsi and drivers/input/misc/drv2624.c (redbull kernel), the
 * live DT (i2c@98c000, pins gpio46/47 "qup13" = TLMM WEST, function 1), gcc-lito.c
 * (wrap1 s3 RCG 0x183a0 / CBCR 0x1839c, vote 0x52008 bits 18-21 + 25). The GENI I2C FIFO
 * code is sweet_touch.c's (sunfish SE7) with this SE's addresses.
 *
 * Boot-arg sweethaptic=1: bring it up (once, on its own thread, 8 s after start);
 * sweethaptic=2: also one 80 ms buzz when it is ready. sweet_haptic_buzz(ms, strength)
 * (strength 1..127, open-loop RTP level) is the kernel API; the poke/command line
 * "v MS [STRENGTH]" calls it (tools/flame-cmd.py 'v 200').
 *
 * 0912: for iOS, sysctl kern.sweet_haptic (write-only, any user) queues one pulse for the
 * driver's thread, which stays up after bring-up and plays requests in order, newest
 * winning: value = ms | strength << 16 (ms 1..2000, strength 1..127; 0 = defaults). The
 * caller never waits on I2C. SweetHaptics.dylib (phone/haptics) maps UIKit's feedback
 * generators and AudioServicesPlaySystemSound(kSystemSoundID_Vibrate) onto it.
 *
 * 0914: the worker follows a level instead of playing fixed pulses: sweet_haptic_drive(strength,
 * ms) keeps the motor on at that RTP level for at least ms more (a newer level replaces it at
 * once), then stops it. /dev/redwood-haptic (bsd/dev/sweet_audio.c) drives it from the waveform
 * iOS plays on its "Actuator" audio device, as on an iPhone X. At most HAP_MAX_ON_MS on without a
 * break, then it rests as long.
 *
 * Writes outside the SE and the motor: GCC branch votes and the SE9 RCG (XO), the two TLMM
 * pin configs, and three PM7250B GPIO1 registers (output high = motor enabled).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "sweet_spmi.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
    integer_t priority, thread_t *new_thread);
extern void thread_deallocate(thread_t);
void sweet_haptic_init(void);
int sweet_haptic_buzz(unsigned ms, unsigned strength);
int sweet_haptic_request(unsigned ms, unsigned strength);
int sweet_haptic_drive(unsigned ms, unsigned strength);

#include <pexpert/arm64/nami_board.h>
#include "nami_geni.h"
#define HAP_ADDR        0x5au

/* SPMI (PMIC arbiter v5, as shim/spmi.c): PM7250B is SID 2, GPIO1 = peripheral 0xc0 */
static uint64_t hap_spmi_chnls_pa, hap_spmi_obs_pa;

/* DRV2624 */
#define DRV_ID          0x00
#define DRV_STATUS      0x01
#define DRV_INT_EN      0x02
#define DRV_MODE        0x07
#define DRV_CONTROL1    0x08
#define DRV_GO          0x0c
#define DRV_CONTROL2    0x0d
#define DRV_RTP         0x0e
#define DRV_RATED       0x1f
#define DRV_OD_CLAMP    0x20
#define DRV_CAL_COMP    0x21
#define DRV_CAL_BEMF    0x22
#define DRV_LOOP        0x23
#define DRV_DRIVE_TIME  0x27
#define DRV_BLK_IDISS   0x28
#define DRV_ZC_OD       0x29
#define DRV_LRA_OL_CTRL 0x2c
#define DRV_OL_PERIOD_H 0x2e
#define DRV_OL_PERIOD_L 0x2f

static struct {
	struct nami_geni_bus *bus;
	vm_offset_t sp_core, sp_cnfg;
	bool ready, dead;
} hp;
static uint32_t hap_se9_khz = 400;      /* SYS-08: 400 kHz Fast Mode (fallback: 100 via se9khz=100 or kern.sweet_se9_khz) */
static bool hap_drv_rtp;                /* SYS-08: DRV_MODE[1:0] already 0 (RTP); skip redundant read-modify-write per tap */
static LCK_GRP_DECLARE(sweet_haptic_grp, "sweet_haptic");
static LCK_MTX_DECLARE(sweet_haptic_lock, &sweet_haptic_grp);
static int hap_sleep_chan;
static int hap_req_chan;
static volatile uint32_t hap_req;       /* pending: ms | strength << 16; 0 = none */
static volatile uint32_t hap_reqs;
#define HAP_MAX_ON_MS   1500u

static uint32_t
hap_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
hap_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
hap_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&hap_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- PM7250B GPIO1 through the APPS EE's SPMI channel (shim/spmi.c) ---- */

static int
hap_spmi(unsigned sid, unsigned addr, bool write, uint8_t *val)
{
	unsigned ppid = (sid << 8) | ((addr >> 8) & 0xffu), n = hap_rd(hp.sp_core, 4) & 0x7ffu, apid = 0xffff, own = 7;
	for (unsigned i = 0; i < n && i < 512; i++) {
		uint32_t map = hap_rd(hp.sp_core, 0x900u + 4u * i);
		if (!map || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		unsigned o = hap_rd(hp.sp_cnfg, 0x700u + 4u * i) & 7u;
		if (apid == 0xffff || o == 0) {
			apid = i;
			own = o;
		}
	}
	if (apid == 0xffff || (write && own != 0)) {
		printf("SWEET HAPTIC: spmi %s %x:%x refused (apid %#x owner %u)\n", write ? "write" : "read", sid, addr, apid, own);
		return -1;
	}
	vm_offset_t ch = ml_io_map((vm_offset_t)(write ? hap_spmi_chnls_pa + 0x10000ULL * apid : hap_spmi_obs_pa + 0x80ULL * apid), 0x1000);
	if (!ch) {
		return -1;
	}
	int bus = sweet_spmi_bus_lock();        /* 1062 */
	if (write) {
		hap_wr(ch, 0x10, *val);
	}
	hap_wr(ch, 0x00, ((write ? 0u : 1u) << 27) | ((addr & 0xffu) << 4));
	for (unsigned i = 0; i < 1000; i++) {
		uint32_t st = hap_rd(ch, 0x08);
		if (st & 1u) {
			if (st & 0x0eu) {
				sweet_spmi_bus_unlock(bus);
				printf("SWEET HAPTIC: spmi %x:%x status %#x\n", sid, addr, st);
				return -1;
			}
			if (!write) {
				*val = (uint8_t)hap_rd(ch, 0x18);
			}
			sweet_spmi_bus_unlock(bus);
			return 0;
		}
		delay(1);
	}
	sweet_spmi_bus_unlock(bus);
	printf("SWEET HAPTIC: spmi %x:%x timeout\n", sid, addr);
	return -1;
}

/* GPIO1 (0xc000): DIG_OUT_SOURCE_CTL 0x44 = 0x80 (high), MODE_CTL 0x40 = 1 (output), EN_CTL 0x46 = 0x80 */
static bool
hap_enable_line(void)
{
	uint8_t type = 0, sub = 0;
	if (hap_spmi(2, 0xc004, false, &type) || hap_spmi(2, 0xc005, false, &sub)) {
		return false;
	}
	if (type != 0x10) {
		printf("SWEET HAPTIC: PM7250B 0xc000 is type %#x subtype %#x, not a GPIO\n", type, sub);
		return false;
	}
	static const struct { uint16_t addr; uint8_t val; } seq[] = { { 0xc044, 0x80 }, { 0xc040, 0x01 }, { 0xc046, 0x80 } };
	for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		uint8_t v = seq[i].val;
		if (hap_spmi(2, seq[i].addr, true, &v)) {
			return false;
		}
	}
	uint8_t mode = 0, src = 0, en = 0;
	(void)hap_spmi(2, 0xc040, false, &mode);
	(void)hap_spmi(2, 0xc044, false, &src);
	(void)hap_spmi(2, 0xc046, false, &en);
	printf("SWEET HAPTIC: PM7250B GPIO1 (subtype %#x) mode %#x out %#x en %#x\n", sub, mode, src, en);
	return true;
}

static int
drv_read(uint8_t reg, uint8_t *val)
{
	return nami_geni_i2c_xfer(hp.bus, HAP_ADDR, &reg, 1, val, 1);
}

static int
drv_write(uint8_t reg, uint8_t val)
{
	uint8_t b[2] = { reg, val };
	return nami_geni_i2c_xfer(hp.bus, HAP_ADDR, b, 2, NULL, 0);
}

static int
drv_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t old = 0;
	int err = drv_read(reg, &old);
	return err ? err : drv_write(reg, (uint8_t)((old & ~mask) | (val & mask)));
}

/* drv2624.c dev_init_platform_data with lito-redfin-haptics.dtsi's values */
static int
drv_config(void)
{
	const unsigned lra = 172, ol_lra = 155;
	uint8_t drive_time = (uint8_t)(5 * (1000 - lra) / lra);
	unsigned ol_period = 1000000000u / (24615u * ol_lra);
	int err = 0;
	err |= drv_bits(DRV_MODE, 0x0c, 0x02 << 2);                     /* pin: interrupt */
	err |= drv_bits(DRV_CONTROL1, 0x80 | 0x40 | 0x10, 0x80 | 0x40 | 0x10);  /* LRA, open loop, auto brake ok */
	err |= drv_bits(DRV_CONTROL2, 0x80, 0x00);                      /* LRA library */
	err |= drv_write(DRV_RATED, 109);
	err |= drv_write(DRV_OD_CLAMP, 161);
	err |= drv_bits(DRV_DRIVE_TIME, 0x1f | 0x80, drive_time);
	err |= drv_bits(DRV_OL_PERIOD_H, 0x03, (uint8_t)((ol_period >> 8) & 3));
	err |= drv_write(DRV_OL_PERIOD_L, (uint8_t)ol_period);
	err |= drv_bits(DRV_LRA_OL_CTRL, 0x01, 1);                      /* sine */
	err |= drv_write(DRV_CAL_COMP, 18);
	err |= drv_write(DRV_CAL_BEMF, 150);
	err |= drv_bits(DRV_LOOP, 0x03, 0);
	err |= drv_bits(DRV_LOOP, 0x0c, 0);
	err |= drv_bits(DRV_LOOP, 0x70, 0);
	err |= drv_bits(DRV_BLK_IDISS, 0xf0, 2 << 4);
	err |= drv_bits(DRV_BLK_IDISS, 0x0f, 2);
	err |= drv_bits(DRV_ZC_OD, 0x03, 0);
	err |= drv_bits(DRV_CONTROL2, 0x20, 1 << 5);                    /* 1 ms waveform interval */
	err |= drv_bits(DRV_MODE, 0x03, 0x00);                          /* RTP */
	return err;
}

int
sweet_haptic_buzz(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		printf("SWEET HAPTIC: not ready\n");
		return ENXIO;
	}
	if (ms == 0 || ms > 2000) {
		ms = 60;
	}
	if (strength == 0 || strength > 127) {
		strength = 127;
	}
	lck_mtx_lock(&sweet_haptic_lock);
	int err = hap_drv_rtp ? 0 : drv_bits(DRV_MODE, 0x03, 0x00);
	if (!err) {
		hap_drv_rtp = true;
	}
	err |= drv_write(DRV_RTP, (uint8_t)strength);
	err |= drv_write(DRV_GO, 0x01);
	if (!err) {
		hap_sleep(ms);
	}
	err |= drv_write(DRV_GO, 0x00);
	uint8_t st = 0;
	(void)drv_read(DRV_STATUS, &st);
	lck_mtx_unlock(&sweet_haptic_lock);
	static unsigned logs;
	if (logs++ < 6 || err) {
		printf("SWEET HAPTIC: buzz %u ms strength %u -> %d (status %#x)\n", ms, strength, err, st);
	}
	return err ? EIO : 0;
}

static void
hap_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweethaptic", &mode, sizeof(mode));
	hap_sleep(8000);
	uint64_t sp_core_pa = 0, sp_cnfg_pa = 0;
	if (!nami_soc_pa(NAMI_PA_SPMI_CORE, &sp_core_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_CNFG, &sp_cnfg_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_CHNLS, &hap_spmi_chnls_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_OBS, &hap_spmi_obs_pa)) {
		printf("SWEET HAPTIC: missing spmi board address, skipping\n");
		goto out;
	}
	hp.sp_core = ml_io_map((vm_offset_t)sp_core_pa, 0x2000);
	hp.sp_cnfg = ml_io_map((vm_offset_t)sp_cnfg_pa, 0x1000);
	if (!hp.sp_core || !hp.sp_cnfg) {
		printf("SWEET HAPTIC: SPMI mapping failed\n");
		goto out;
	}
	if (!hap_enable_line()) {
		goto out;
	}
	hap_sleep(5);
	uint32_t khz = hap_se9_khz;
	(void)PE_parse_boot_argn("se9khz", &khz, sizeof(khz));
	hp.bus = nami_geni_i2c_open_se(NAMI_PA_HAPTICS_SE, khz, true);
	if (!hp.bus) {
		printf("SWEET HAPTIC: SE9 I2C open failed\n");
		goto out;
	}
	if (khz != nami_geni_i2c_get_khz(hp.bus)) {
		(void)nami_geni_i2c_set_khz(hp.bus, khz);
	}
	hap_se9_khz = nami_geni_i2c_get_khz(hp.bus);
	uint8_t id = 0xff, st = 0xff;
	int err = drv_read(DRV_ID, &id);
	(void)drv_read(DRV_STATUS, &st);
	printf("SWEET HAPTIC: drv2624 id %#x status %#x (err %d, irq %#x)\n", id, st, err,
	    nami_geni_bus_last_irq(hp.bus));
	if (err || (id & 0xf0) != 0x00) {
		printf("SWEET HAPTIC: no DRV2624 at 0x5a\n");
		goto out;
	}
	err = drv_config();
	printf("SWEET HAPTIC: configured (LRA open loop, rated 109, clamp 161, SE9 %u kHz) -> %d\n", hap_se9_khz, err);
	if (!err) {
		hap_drv_rtp = true;
		hp.ready = true;
		if (mode >= 2) {
			(void)sweet_haptic_buzz(80, 127);
		}
	}
	/* 0912/0914: the worker: the motor on at the newest level until its time is up. */
	{
		bool on = false;
		uint8_t level = 0;
		uint64_t until = 0, on_since = 0, rest_until = 0;
		unsigned drives = 0;
		while (hp.ready && !hp.dead) {
			uint64_t now = mach_absolute_time(), deadline;
			if (on) {
				deadline = until;
			} else {
				clock_interval_to_deadline(60000, NSEC_PER_MSEC, &deadline);
			}
			(void)assert_wait_deadline(&hap_req_chan, THREAD_UNINT, deadline);
			if (hap_req != 0 || (on && now >= until)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			now = mach_absolute_time();
			uint32_t req = __atomic_exchange_n(&hap_req, 0, __ATOMIC_ACQ_REL);
			if (req && now >= rest_until) {
				unsigned ms = req & 0xffffu, strength = (req >> 16) & 0xffu;
				uint64_t t;
				clock_interval_to_deadline(ms, NSEC_PER_MSEC, &t);
				int err = 0;
				lck_mtx_lock(&sweet_haptic_lock);
				if (!on) {
					if (!hap_drv_rtp) {
						err |= drv_bits(DRV_MODE, 0x03, 0x00);
						if (!err) {
							hap_drv_rtp = true;
						}
					}
					err |= drv_write(DRV_RTP, (uint8_t)strength);
					err |= drv_write(DRV_GO, 0x01);
					on = true;
					on_since = now;
					until = t;
				} else {
					if (strength != level) {
						err |= drv_write(DRV_RTP, (uint8_t)strength);
					}
					until = t > until ? t : until;
				}
				lck_mtx_unlock(&sweet_haptic_lock);
				level = (uint8_t)strength;
				if (drives++ < 12 || err) {
					printf("SWEET HAPTIC: drive %u ms level %u%s -> %d\n", ms, strength,
					    on && now != on_since ? " (held)" : "", err);
				}
				if (err) {
					hp.dead = true;
				}
			}
			uint64_t max_on;
			nanoseconds_to_absolutetime((uint64_t)HAP_MAX_ON_MS * NSEC_PER_MSEC, &max_on);
			if (on && (now >= until || hp.dead || now - on_since >= max_on)) {
				lck_mtx_lock(&sweet_haptic_lock);
				(void)drv_write(DRV_GO, 0x00);
				lck_mtx_unlock(&sweet_haptic_lock);
				if (now - on_since >= max_on) {
					rest_until = now + max_on;
					printf("SWEET HAPTIC: on for %u ms: resting as long\n", HAP_MAX_ON_MS);
				}
				on = false;
				level = 0;
			}
		}
	}
out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

/* The motor on at strength (1..127) for at least ms more, from the driver's thread; newest wins. */
int
sweet_haptic_drive(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		return ENXIO;
	}
	ms = ms == 0 ? 1 : ms > 2000 ? 2000 : ms;
	strength = strength == 0 ? 1 : strength > 127 ? 127 : strength;
	__atomic_store_n(&hap_req, ms | (strength << 16), __ATOMIC_RELEASE);
	hap_reqs++;
	thread_wakeup(&hap_req_chan);
	return 0;
}

/* A pulse (kern.sweet_haptic): 0 = defaults (60 ms, full strength). */
int
sweet_haptic_request(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		return ENXIO;
	}
	if (ms == 0 || ms > 2000) {
		ms = 60;
	}
	if (strength == 0 || strength > 127) {
		strength = 127;
	}
	return sweet_haptic_drive(ms, strength);
}

static int
sysctl_sweet_haptic SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0;
	int changed = 0;
	int error = sysctl_io_number(req, (int)hap_reqs, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_haptic_request((unsigned)value & 0xffffu, ((unsigned)value >> 16) & 0xffu);
}
SYSCTL_PROC(_nami_audio, OID_AUTO, haptic, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_haptic, "I", "SWEET vibration: write ms | strength << 16");

static int
sysctl_sweet_se9_khz SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)hap_se9_khz;
	int changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 100 && value != 400) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_haptic_lock);
	if (hp.bus != NULL) {
		(void)nami_geni_i2c_set_khz(hp.bus, (unsigned)value);
		hap_se9_khz = nami_geni_i2c_get_khz(hp.bus);
		printf("SWEET HAPTIC: SE9 I2C clock set to %u kHz\n", hap_se9_khz);
	} else {
		hap_se9_khz = (unsigned)value;
	}
	lck_mtx_unlock(&sweet_haptic_lock);
	return 0;
}
SYSCTL_PROC(_nami_audio, OID_AUTO, se9_khz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_se9_khz, "I", "SYS-08: QUPv3 SE9 I2C bus clock in kHz (100 or 400)");

void
sweet_haptic_init(void)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweethaptic", &mode, sizeof(mode));
	if (!mode) {
		return;
	}
	thread_t t;
	if (kernel_thread_start_priority(hap_thread, NULL, 92, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}

#include "nami_haptic.h"
#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_poke.h"
static void
sweet_haptic_poke_v(const char *s, const char *end)
{
	uint64_t a = 0, b = 0;
	(void)nami_poke_num(&s, end, &a);
	bool hb = nami_poke_num(&s, end, &b);
	printf("POKE: v %llu ms -> %d\n", a, sweet_haptic_buzz((unsigned)a, hb ? (unsigned)b : 127));
}
#endif
static const struct nami_haptic_ops sweet_haptic_ops = {
	.drive   = sweet_haptic_drive,
	.request = sweet_haptic_request,
};

static void
sweet_haptic_startup(void)
{
	nami_haptic_register(&sweet_haptic_ops);
#if CONFIG_NAMI_BRINGUP_DEBUG
	nami_poke_register_op('v', false, sweet_haptic_poke_v);
#endif
	sweet_haptic_init();
}

#include "nami_startup.h"
NAMI_STARTUP_ENTRY(90, "haptic", sweet_haptic_startup);
#endif /* ARM64_BOARD_CONFIG_SWEET */

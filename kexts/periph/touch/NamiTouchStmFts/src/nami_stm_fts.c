/*
 * NamiTouchStmFts — STMicroelectronics FTS5CU56A (stm,fts_touch) I2C touch kext for Samsung Galaxy S20 FE (r8q).
 * Directly maps SM8250 TLMM NORTH tile (0x0f900000) for SDA=12, SCL=13, INT=15, LDO_EN=92 @ I2C 0x49,
 * coalesces buffered FIFO moves per drain (matching NamiTouchSecTS), and posts clean real-dt events to SweetHID.
 */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_display.h"
#include "nami_kext.h"

extern int printf(const char *fmt, ...);
extern void delay(int usec);
extern uint64_t mach_absolute_time(void);
extern void sweet_hid_touch_at(int finger, int down, int x, int y, uint64_t stamp);

#define TLMM_NORTH_PA   0x0f900000ull
#define TLMM_NORTH_SZ   0x00100000u
#define PIN_SDA         12u
#define PIN_SCL         13u
#define PIN_INT         15u
#define PIN_LDO_EN      92u
#define FTS_ADDR        0x49u
#define FTS_EVENT_SIZE  16u
#define FTS_MAX_X       4095u
#define FTS_MAX_Y       4095u
#define SCREEN_W        1080u
#define SCREEN_H        2400u

#define CFG_PULL_NONE   0u
#define CFG_PULL_UP     3u
#define CFG_OUTPUT      (1u << 9)

static vm_offset_t tlmm_north;
static int fts_sleep_chan;

static inline uint32_t tlmm_rd(uint32_t off) {
	uint32_t v = *(volatile uint32_t *)(tlmm_north + off);
	__asm__ volatile ("dsb ld" ::: "memory");
	return v;
}
static inline void tlmm_wr(uint32_t off, uint32_t v) {
	*(volatile uint32_t *)(tlmm_north + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void pin_in_pu(uint32_t p)  { tlmm_wr(p * 0x1000u + 0x00u, CFG_PULL_UP); }
static inline void pin_out_lo(uint32_t p) { tlmm_wr(p * 0x1000u + 0x04u, 0u); tlmm_wr(p * 0x1000u + 0x00u, CFG_OUTPUT | CFG_PULL_NONE); }
static inline void pin_out_hi(uint32_t p) { tlmm_wr(p * 0x1000u + 0x04u, 2u); tlmm_wr(p * 0x1000u + 0x00u, CFG_OUTPUT | CFG_PULL_NONE); }
static inline int  pin_rd(uint32_t p)     { return (tlmm_rd(p * 0x1000u + 0x04u) & 1u) ? 1 : 0; }

static inline void sda_hi(void) { pin_in_pu(PIN_SDA); }
static inline void sda_lo(void) { pin_out_lo(PIN_SDA); }
static inline void scl_hi(void) { pin_in_pu(PIN_SCL); }
static inline void scl_lo(void) { pin_out_lo(PIN_SCL); }

static void
sleep_ms(uint32_t ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&fts_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
scl_wait_hi(void)
{
	scl_hi();
	for (int i = 0; i < 200; i++) {
		if (pin_rd(PIN_SCL)) break;
		delay(1);
	}
	delay(1);
}

static void
i2c_start(void)
{
	sda_hi();
	scl_wait_hi();
	sda_lo();
	delay(1);
	scl_lo();
	delay(1);
}

static void
i2c_stop(void)
{
	sda_lo();
	delay(1);
	scl_wait_hi();
	sda_hi();
	delay(2);
}

static bool
i2c_tx_byte(uint8_t b)
{
	for (int i = 7; i >= 0; i--) {
		if ((b >> i) & 1) sda_hi(); else sda_lo();
		delay(1);
		scl_wait_hi();
		scl_lo();
	}
	sda_hi();
	delay(1);
	scl_wait_hi();
	bool ack = (pin_rd(PIN_SDA) == 0);
	scl_lo();
	return ack;
}

static uint8_t
i2c_rx_byte(bool ack)
{
	uint8_t b = 0;
	sda_hi();
	for (int i = 7; i >= 0; i--) {
		scl_wait_hi();
		if (pin_rd(PIN_SDA)) b |= (uint8_t)(1u << i);
		scl_lo();
	}
	if (ack) sda_lo(); else sda_hi();
	scl_wait_hi();
	scl_lo();
	sda_hi();
	return b;
}

static bool
fts_write(const uint8_t *buf, unsigned len)
{
	i2c_start();
	if (!i2c_tx_byte((uint8_t)(FTS_ADDR << 1))) { i2c_stop(); return false; }
	for (unsigned i = 0; i < len; i++) {
		if (!i2c_tx_byte(buf[i])) { i2c_stop(); return false; }
	}
	i2c_stop();
	return true;
}

static bool
fts_read_reg(uint8_t reg, uint8_t *out, unsigned len)
{
	i2c_start();
	if (!i2c_tx_byte((uint8_t)(FTS_ADDR << 1))) { i2c_stop(); return false; }
	if (!i2c_tx_byte(reg)) { i2c_stop(); return false; }
	i2c_start();
	if (!i2c_tx_byte((uint8_t)((FTS_ADDR << 1) | 1u))) { i2c_stop(); return false; }
	for (unsigned i = 0; i < len; i++) {
		out[i] = i2c_rx_byte(i + 1 < len);
	}
	i2c_stop();
	return true;
}

static void
fts_thread(void *arg, wait_result_t wr)
{
	(void)arg; (void)wr;
	sleep_ms(15000);
	tlmm_north = nami_kpi_io_map(TLMM_NORTH_PA, TLMM_NORTH_SZ, NAMI_IO_MAP_DEVICE);
	if (!tlmm_north) {
		printf("NAMI STMFTS: failed to map TLMM NORTH 0x%llx\n", TLMM_NORTH_PA);
		return;
	}

	/* Enable 3.0V touch LDO (gpio92) and configure INT (gpio15) */
	pin_out_hi(PIN_LDO_EN);
	pin_in_pu(PIN_INT);
	sda_hi();
	scl_hi();
	sleep_ms(30);

	uint8_t id[5] = {0};
	if (!fts_read_reg(0x22, id, 5)) {
		printf("NAMI STMFTS: device ID read failed at 0x%02x\n", FTS_ADDR);
		return;
	}
	printf("NAMI STMFTS: chip id %02x %02x %02x %02x %02x\n", id[0], id[1], id[2], id[3], id[4]);

	{
		uint8_t clr = 0x62;
		uint8_t tt[3] = { 0x30, 0x01, 0x00 };
		uint8_t sm[3] = { 0xA0, 0x00, 0x01 };
		uint8_t on = 0x10;
		fts_write(&clr, 1);
		fts_write(tt, 3);
		fts_write(sm, 3);
		fts_write(&on, 1);
		sleep_ms(20);
		fts_write(&clr, 1);
	}
	printf("NAMI STMFTS: scanning enabled (1080x2400, coalesced, wake-rearm)\n");

	/* Clear bottom letterbox strip (rows ~2330..2400) in both FB buffers to pure OLED black */
	vm_offset_t fb0_tail = nami_kpi_io_map(0x9c9a0000ull, 0x60000u, NAMI_IO_MAP_WCOMB);
	if (fb0_tail) memset((void *)fb0_tail, 0, 0x60000u);
	vm_offset_t fb1_tail = nami_kpi_io_map(0x9d3a0000ull, 0x60000u, NAMI_IO_MAP_WCOMB);
	if (fb1_tail) memset((void *)fb1_tail, 0, 0x60000u);

	bool down_map[10] = {false};
	int last_x[10] = {0}, last_y[10] = {0};
	uint8_t ev[FTS_EVENT_SIZE];
	bool was_off = false;

	for (;;) {
		if (sweet_display_off) {
			if (!was_off) {
				was_off = true;
				uint64_t t = mach_absolute_time();
				for (int i = 0; i < 10; i++) {
					if (down_map[i]) {
						down_map[i] = false;
						sweet_hid_touch_at(i, 0, last_x[i], last_y[i], t);
					}
				}
			}
			sleep_ms(50);
			continue;
		}
		if (was_off) {
			was_off = false;
			sleep_ms(180);
			pin_out_hi(PIN_LDO_EN);
			pin_in_pu(PIN_INT);
			sda_hi();
			scl_hi();
			uint8_t clr = 0x62;
			uint8_t tt[3] = { 0x30, 0x01, 0x00 };
			uint8_t sm[3] = { 0xA0, 0x00, 0x01 };
			uint8_t on = 0x10;
			fts_write(&clr, 1);
			fts_write(tt, 3);
			fts_write(sm, 3);
			fts_write(&on, 1);
			sleep_ms(20);
			fts_write(&clr, 1);
			printf("NAMI STMFTS: re-armed after display wake\n");
		}
		if (pin_rd(PIN_INT) == 0) {
			uint32_t pend = 0;
			int px[10], py[10];
			for (int n = 0; n < 31; n++) {
				if (!fts_read_reg(0x60, ev, FTS_EVENT_SIZE)) break;
				if ((ev[0] == 0 && ev[1] == 0 && ev[2] == 0 && ev[3] == 0 && ev[7] == 0) ||
				    (ev[0] == 0xff && ev[1] == 0xff)) break;

				uint8_t eid = ev[0] & 0x03u;
				uint8_t tid = (ev[0] >> 2) & 0x0fu;
				uint8_t action = (ev[0] >> 6) & 0x03u;
				if (eid == 0 && tid < 10 && action != 0) {
					uint16_t rx = (uint16_t)(((uint16_t)ev[1] << 4) | (ev[3] >> 4));
					uint16_t ry = (uint16_t)(((uint16_t)ev[2] << 4) | (ev[3] & 0x0fu));
					int sx = (int)((uint32_t)rx * SCREEN_W / FTS_MAX_X);
					int sy = (int)((uint32_t)ry * SCREEN_H / FTS_MAX_Y);
					if (sx < 0) sx = 0; if (sx >= (int)SCREEN_W) sx = (int)SCREEN_W - 1;
					if (sy < 0) sy = 0; if (sy >= (int)SCREEN_H) sy = (int)SCREEN_H - 1;

					if (action == 3) {
						/* Flush any held move for this finger before UP */
						if (pend & (1u << tid)) {
							pend &= ~(1u << tid);
							sweet_hid_touch_at((int)tid, 1, px[tid], py[tid], mach_absolute_time());
						}
						if (down_map[tid]) {
							down_map[tid] = false;
							sweet_hid_touch_at((int)tid, 0, last_x[tid], last_y[tid], mach_absolute_time());
						}
					} else if (!down_map[tid]) {
						/* Immediate DOWN */
						down_map[tid] = true;
						last_x[tid] = sx;
						last_y[tid] = sy;
						sweet_hid_touch_at((int)tid, 1, sx, sy, mach_absolute_time());
					} else {
						/* Coalesce MOVE to latest coordinate in this drain */
						last_x[tid] = sx;
						last_y[tid] = sy;
						px[tid] = sx;
						py[tid] = sy;
						pend |= (1u << tid);
					}
				}
				if ((ev[7] & 0x1fu) == 0) break;
			}
			/* Emit at most one coalesced MOVE per active finger with fresh timestamp */
			if (pend) {
				uint64_t stamp = mach_absolute_time();
				for (int tid = 0; tid < 10; tid++) {
					if (pend & (1u << tid)) {
						sweet_hid_touch_at(tid, 1, px[tid], py[tid], stamp);
					}
				}
			}
			sleep_ms(3);
		} else {
			/* Faster poll while any finger is down so swipe dt stays ~6-8 ms */
			bool any_down = false;
			for (int i = 0; i < 10; i++) if (down_map[i]) { any_down = true; break; }
			sleep_ms(any_down ? 3 : 6);
		}
	}
}

static void
nami_stm_fts_init(void)
{
	thread_t th = THREAD_NULL;
	(void)kernel_thread_start(fts_thread, NULL, &th);
	if (th != THREAD_NULL) thread_deallocate(th);
}

NAMI_STARTUP_ENTRY(60, "stm_fts", nami_stm_fts_init);
NAMI_KEXT_META("NamiTouchStmFts", "2.0.0");

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_tlmm.h"
#include "nami_geni.h"
#include "nami_kpi.h"
#include "nami_qcom_soc.h"
#include "nami_bt_qca6390_uart.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

#define SE6_PA          0x00998000ULL
#define WRAP0_PA        0x009c0000ULL
#define GCC_PA          0x00100000ULL
#define SE6_INTID       (607u + 32u)     /* GIC SPI 607 -> INTID 639 */
#define SE6_PIN_FIRST   16u              /* GPIO 16 CTS, 17 RTS, 18 TX, 19 RX (func 1) */
#define SE6_PIN_SWCTRL  124u             /* QCA6390 SW_CTRL */
#define SE6_VOTE_OFF    0x52008u
#define SE6_VOTE_BITS   ((1u << 9) | (1u << 8) | (1u << 6) | (1u << 7) | (1u << 16))
#define SE6_CBCR_0      0x17004u
#define SE6_CBCR_1      0x17008u
#define SE6_CBCR_2      0x1772cu
#define SE6_RCG_OFF     0x17730u
#define SE6_RING        16384u

/* SE registers */
#define GENI_STATUS     NAMI_GENI_STATUS
#define M_CLK_CFG       NAMI_GENI_M_CLK_CFG
#define S_CLK_CFG       NAMI_GENI_S_CLK_CFG
#define IF_DISABLE_RO   NAMI_GENI_IF_DISABLE_RO
#define FW_REVISION     NAMI_GENI_FW_REVISION
#define CLK_SEL         NAMI_GENI_CLK_SEL
#define UART_LOOPBACK   NAMI_GENI_LOOPBACK
#define BYTE_GRAN       NAMI_GENI_BYTE_GRAN
#define TX_TRANS_CFG    NAMI_GENI_TX_TRANS_CFG
#define TX_PACK0        NAMI_GENI_TX_PACK0
#define TX_PACK1        NAMI_GENI_TX_PACK1
#define TX_WORD_LEN     NAMI_GENI_TX_WORD_LEN
#define TX_STOP_LEN     NAMI_GENI_TX_LEN
#define TX_TRANS_LEN    NAMI_GENI_RX_LEN
#define RX_TRANS_CFG    NAMI_GENI_RX_TRANS_CFG
#define RX_PACK0        NAMI_GENI_RX_PACK0
#define RX_PACK1        NAMI_GENI_RX_PACK1
#define RX_WORD_LEN     NAMI_GENI_RX_WORD_LEN
#define RX_STALE_CNT    0x294u
#define TX_PARITY       0x2a4u
#define RX_PARITY       0x2a8u
#define MANUAL_RFR      0x2acu
#define M_CMD0          NAMI_GENI_M_CMD0
#define M_IRQ_STATUS    NAMI_GENI_M_IRQ_STATUS
#define M_IRQ_EN        NAMI_GENI_M_IRQ_EN
#define M_IRQ_CLEAR     NAMI_GENI_M_IRQ_CLEAR
#define S_CMD0          NAMI_GENI_S_CMD0
#define S_IRQ_STATUS    NAMI_GENI_S_IRQ_STATUS
#define S_IRQ_EN        NAMI_GENI_S_IRQ_EN
#define S_IRQ_CLEAR     NAMI_GENI_S_IRQ_CLEAR
#define TX_FIFO         NAMI_GENI_TX_FIFO
#define RX_FIFO         NAMI_GENI_RX_FIFO
#define TX_FIFO_STATUS  NAMI_GENI_TX_FIFO_STATUS
#define RX_FIFO_STATUS  NAMI_GENI_RX_FIFO_STATUS
#define TX_WM           NAMI_GENI_TX_WM
#define RX_WM           NAMI_GENI_RX_WM
#define RX_RFR_WM       NAMI_GENI_RX_RFR_WM
#define DMA_TX_IRQ_STAT NAMI_GENI_DMA_TX_IRQ_STAT
#define DMA_TX_IRQ_CLR  NAMI_GENI_DMA_TX_IRQ_CLR
#define DMA_RX_IRQ_STAT NAMI_GENI_DMA_RX_IRQ_STAT
#define DMA_RX_IRQ_CLR  NAMI_GENI_DMA_RX_IRQ_CLR
#define SE_IRQ_EN       NAMI_GENI_SE_IRQ_EN
#define HW_PARAM_0      NAMI_GENI_HW_PARAM_0
#define HW_PARAM_1      NAMI_GENI_HW_PARAM_1

#define M_ACTIVE        NAMI_GENI_M_ACTIVE
#define S_ACTIVE        NAMI_GENI_S_ACTIVE
#define CMD_DONE        NAMI_GENI_CMD_DONE
#define S_RX_WR_ERR     (1u << 25)
#define S_RX_WM_IRQ     NAMI_GENI_RX_WM_IRQ
#define S_RX_LAST_IRQ   NAMI_GENI_RX_LAST_IRQ
#define S_GP_IRQS       (0xfu << 9)
#define M_TX_WM_IRQ     NAMI_GENI_TX_WM_IRQ
#define M_COMMON_EN     (0x7eu | (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29))
#define S_COMMON_EN     (0x3eu | (0x1fu << 9) | (1u << 24) | (1u << 25))
#define S_RX_EN         (S_RX_WM_IRQ | S_RX_LAST_IRQ)
#define CTS_MASK        (1u << 1)
#define RFR_NOT_READY   ((1u << 31) | (1u << 1))
#define UART_START      (1u << 27)
#define PACK0           0x0004380eu
#define PACK1           0x000c3e0eu
#define SE_IRQ_GENI     0xcu

/* SM8250 gcc_qupv3_wrap0_s6_clk_src (GPLL0_EVEN = 300 MHz at src=6, CXO = 19.2 MHz at src=0) */
static const struct {
	uint32_t rate;
	uint8_t src, hid;
	uint16_t m, n;
} se6_rows[] = {
	{ 7372800,   6, 1, 384,  15625 },
	{ 14745600,  6, 1, 768,  15625 },
	{ 19200000,  0, 1, 0,    0     },
	{ 29491200,  6, 1, 1536, 15625 },
	{ 32000000,  6, 1, 8,    75    },
	{ 48000000,  6, 1, 4,    25    },
	{ 50000000,  6, 11, 0,   0     },
	{ 64000000,  6, 1, 16,   75    },
	{ 75000000,  6, 7, 0,    0     },
	{ 80000000,  6, 1, 4,    15    },
	{ 96000000,  6, 1, 8,    25    },
	{ 102400000, 6, 1, 128,  375   },
	{ 117964800, 6, 1, 6144, 15625 },
};

static LCK_GRP_DECLARE(qgu_grp, "qca6390-uart");
static LCK_SPIN_DECLARE(qgu_spin, &qgu_grp);
static LCK_MTX_DECLARE(qgu_mtx, &qgu_grp);

static struct {
	vm_offset_t se, wrap, gcc17, gcc52;
	bool mapped, hw_ok, irq_attached, open, rx_masked, abort_rx, sw_ctrl_ok;
	unsigned depth, os;
	uint32_t baud, src_hz, divider;
	uint32_t ring_head, ring_tail;
	uint32_t irqs, rx_overruns, rx_parity_break, ring_full, tx_timeouts, spurious;
	uint64_t rx_bytes, tx_bytes;
	int rx_chan, tx_chan;
} qgu;
static uint8_t qgu_ring[SE6_RING];

#define QRD(b, o)    nami_geni_rd((b), (o))
#define QWR(b, o, v) nami_geni_wr((b), (o), (v))
#define SE_RD(o)     nami_geni_rd(qgu.se, (o))
#define SE_WR(o, v)  nami_geni_wr(qgu.se, (o), (v))

static boolean_t
qgu_lock(void)
{
	boolean_t s = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&qgu_spin);
	return s;
}

static void
qgu_unlock(boolean_t s)
{
	lck_spin_unlock(&qgu_spin);
	(void)ml_set_interrupts_enabled(s);
}

static bool
qgu_sleep(void *chan, unsigned us)
{
	uint64_t dl;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &dl);
	(void)assert_wait_deadline(chan, THREAD_UNINT, dl);
	return thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED;
}

static bool
qgu_map(void)
{
	if (qgu.mapped) {
		return true;
	}
	qgu.se    = ml_io_map((vm_offset_t)SE6_PA, 0x1000);
	qgu.wrap  = ml_io_map((vm_offset_t)WRAP0_PA, 0x1000);
	qgu.gcc17 = ml_io_map((vm_offset_t)(GCC_PA + 0x17000ULL), 0x1000);
	qgu.gcc52 = ml_io_map((vm_offset_t)(GCC_PA + 0x52000ULL), 0x1000);
	bool pins_ok = true;
	for (unsigned i = 0; i < 4; i++) {
		pins_ok = pins_ok && nami_tlmm_pin_ready(SE6_PIN_FIRST + i);
	}
	qgu.sw_ctrl_ok = nami_tlmm_pin_ready(SE6_PIN_SWCTRL);
	qgu.mapped = qgu.se && qgu.wrap && qgu.gcc17 && qgu.gcc52 && pins_ok;
	if (!qgu.mapped) {
		printf("SWEET BTUART6: mapping failed\n");
	}
	return qgu.mapped;
}

static bool
qgu_clocks(void)
{
	uint32_t v = QRD(qgu.gcc52, SE6_VOTE_OFF - 0x52000u);
	QWR(qgu.gcc52, SE6_VOTE_OFF - 0x52000u, v | SE6_VOTE_BITS);
	static const uint32_t cbcrs[3] = {
		SE6_CBCR_0 - 0x17000u,
		SE6_CBCR_1 - 0x17000u,
		SE6_CBCR_2 - 0x17000u,
	};
	for (unsigned i = 0; i < 3; i++) {
		/* SM8250: skip CLK_OFF poll if HWCG (bit 1) is set */
		if ((QRD(qgu.gcc17, cbcrs[i]) & 2u) != 0) {
			continue;
		}
		bool on = false;
		for (unsigned t = 0; t < 1000; t++) {
			if ((QRD(qgu.gcc17, cbcrs[i]) & (1u << 31)) == 0) {
				on = true;
				break;
			}
			delay(10);
		}
		if (!on) {
			printf("SWEET BTUART6: GCC clock %u (%#x) stuck off (%#x)\n",
			    i, cbcrs[i] + 0x17000u, QRD(qgu.gcc17, cbcrs[i]));
			return false;
		}
	}
	return true;
}

static bool
qgu_fits(uint32_t rate, uint32_t want, uint32_t *div)
{
	if (!want || rate + want / 50 < want) {
		return false;
	}
	uint32_t d = (rate + want / 2) / want;
	if (d < 1 || d > 4095) {
		return false;
	}
	uint32_t got = rate / d, tol = want / 50;
	if ((got > want ? got - want : want - got) > tol) {
		return false;
	}
	*div = d;
	return true;
}

static int
qgu_set_clock(uint32_t baud)
{
	uint32_t want = baud * qgu.os, div = 0, rate = 0;
	unsigned i;
	for (i = 0; i < sizeof(se6_rows) / sizeof(se6_rows[0]); i++) {
		if (qgu_fits(se6_rows[i].rate, want, &div)) {
			break;
		}
	}
	if (i == sizeof(se6_rows) / sizeof(se6_rows[0])) {
		return EINVAL;
	}
	rate = se6_rows[i].rate;
	uint32_t rcg = SE6_RCG_OFF - 0x17000u;
	if (se6_rows[i].n) {
		QWR(qgu.gcc17, rcg + 0x8u, se6_rows[i].m);
		QWR(qgu.gcc17, rcg + 0xcu, ~(uint32_t)(se6_rows[i].n - se6_rows[i].m) & 0xffffu);
		QWR(qgu.gcc17, rcg + 0x10u, ~(uint32_t)se6_rows[i].n & 0xffffu);
	}
	uint32_t cfg = QRD(qgu.gcc17, rcg + 4u) & ~(0x371fu | (1u << 20));
	cfg |= se6_rows[i].hid | ((uint32_t)se6_rows[i].src << 8) | (se6_rows[i].n ? (2u << 12) : 0u);
	QWR(qgu.gcc17, rcg + 4u, cfg);
	QWR(qgu.gcc17, rcg, QRD(qgu.gcc17, rcg) | 1u);
	for (unsigned t = 0; t < 500 && (QRD(qgu.gcc17, rcg) & 1u); t++) {
		delay(10);
	}
	SE_WR(CLK_SEL, 0);
	SE_WR(M_CLK_CFG, (div << 4) | 1u);
	SE_WR(S_CLK_CFG, (div << 4) | 1u);
	qgu.baud = baud;
	qgu.src_hz = rate;
	qgu.divider = div;
	return 0;
}

static unsigned
qgu_drain_locked(void)
{
	unsigned got = 0;
	for (;;) {
		uint32_t s = SE_RD(RX_FIFO_STATUS), wc = s & 0x1ffffffu;
		if (!wc) {
			break;
		}
		if (SE6_RING - (qgu.ring_head - qgu.ring_tail) < 4) {
			if (!qgu.rx_masked) {
				qgu.ring_full++;
				SE_WR(S_IRQ_EN, SE_RD(S_IRQ_EN) & ~S_RX_EN);
				qgu.rx_masked = true;
			}
			break;
		}
		uint32_t w = SE_RD(RX_FIFO);
		unsigned nb = (wc == 1 && (s >> 31) && ((s >> 28) & 7)) ? ((s >> 28) & 7) : 4;
		for (unsigned i = 0; i < nb; i++) {
			qgu_ring[qgu.ring_head++ % SE6_RING] = (uint8_t)(w >> (8 * i));
		}
		got += nb;
	}
	qgu.rx_bytes += got;
	return got;
}

static void
qgu_isr(__unused void *arg)
{
	lck_spin_lock(&qgu_spin);
	qgu.irqs++;
	uint32_t m = SE_RD(M_IRQ_STATUS), s = SE_RD(S_IRQ_STATUS);
	uint32_t dt = SE_RD(DMA_TX_IRQ_STAT), dr = SE_RD(DMA_RX_IRQ_STAT);
	SE_WR(M_IRQ_CLEAR, m);
	SE_WR(S_IRQ_CLEAR, s);
	if (dt | dr) {
		SE_WR(DMA_TX_IRQ_CLR, dt);
		SE_WR(DMA_RX_IRQ_CLR, dr);
	}
	if (s & S_RX_WR_ERR) {
		qgu.rx_overruns++;
	}
	if (s & S_GP_IRQS) {
		qgu.rx_parity_break++;
	}
	unsigned got = qgu_drain_locked();
	bool tx = (m & (M_TX_WM_IRQ | CMD_DONE)) != 0;
	if (m & M_TX_WM_IRQ) {
		SE_WR(M_IRQ_EN, SE_RD(M_IRQ_EN) & ~M_TX_WM_IRQ);
	}
	if (!m && !s && !dt && !dr && !got && ++qgu.spurious > 100000) {
		nami_kpi_irq_set_mask(SE6_INTID, true);
		qgu.irq_attached = false;
	}
	lck_spin_unlock(&qgu_spin);
	if (got) {
		thread_wakeup(&qgu.rx_chan);
	}
	if (tx) {
		thread_wakeup(&qgu.tx_chan);
	}
}

static void
qgu_stop_rx(void)
{
	nami_geni_se_cancel_abort_s(qgu.se);
	boolean_t st = qgu_lock();
	(void)qgu_drain_locked();
	SE_WR(S_IRQ_CLEAR, 0xffffffffu);
	qgu_unlock(st);
}

static void
qgu_cancel_tx(void)
{
	nami_geni_se_cancel_abort_m(qgu.se);
}

static void
qgu_set_flow_hw(bool on)
{
	uint32_t t = SE_RD(TX_TRANS_CFG);
	SE_WR(TX_TRANS_CFG, on ? (t & ~CTS_MASK) : (t | CTS_MASK));
	SE_WR(MANUAL_RFR, on ? 0 : RFR_NOT_READY);
}

static bool
qgu_hw_init(void)
{
	if (!qgu_map() || !qgu_clocks()) {
		return false;
	}
	uint32_t fw = SE_RD(FW_REVISION), ifd = SE_RD(IF_DISABLE_RO);
	uint32_t p0 = SE_RD(HW_PARAM_0), p1 = SE_RD(HW_PARAM_1);
	uint32_t hw = QRD(qgu.wrap, 0x4), status = SE_RD(GENI_STATUS);
	printf("SWEET BTUART6: SE6 fw %#x (protocol %u), FIFO %s, QUP %#x, status %#x, TX %ux%u, RX %ux%u\n",
	    fw, (fw >> 8) & 0xffu, (ifd & 1u) ? "disabled" : "enabled", hw, status,
	    (p0 >> 16) & 0x3fu, (p0 >> 24) & 0x3fu, (p1 >> 16) & 0x3fu, (p1 >> 24) & 0x3fu);
	if (((fw >> 8) & 0xffu) != 2u) {
		printf("SWEET BTUART6: SE6 is not UART protocol (2)\n");
		return false;
	}
	if ((ifd & 1u) || ((p0 >> 24) & 0x3fu) != 32u || ((p1 >> 24) & 0x3fu) != 32u || ((p0 >> 16) & 0x3fu) < 4u) {
		printf("SWEET BTUART6: unusable FIFO geometry\n");
		return false;
	}
	qgu.depth = (p0 >> 16) & 0x3fu;
	qgu.os = (hw >= 0x20050000u && hw != 0xffffffffu) ? 16u : 32u;

	static const unsigned pull[4] = {
		NAMI_GPIO_PULL_NONE, NAMI_GPIO_PULL_DOWN, NAMI_GPIO_PULL_UP, NAMI_GPIO_PULL_NONE
	};
	for (unsigned i = 0; i < 4; i++) {
		(void)nami_gpio_cfg(SE6_PIN_FIRST + i, 1u, pull[i], NAMI_GPIO_DRV_2MA, false, false);
	}
	if (status & (M_ACTIVE | S_ACTIVE)) {
		qgu_cancel_tx();
		qgu_stop_rx();
	}
	nami_geni_se_fifo_common_init(qgu.se);
	SE_WR(RX_STALE_CNT, 10 * 16);
	SE_WR(TX_PACK0, PACK0);
	SE_WR(TX_PACK1, PACK1);
	SE_WR(RX_PACK0, PACK0);
	SE_WR(RX_PACK1, PACK1);
	SE_WR(BYTE_GRAN, 0);
	SE_WR(RX_WM, qgu.depth / 2);
	SE_WR(RX_RFR_WM, ((p1 >> 16) & 0x3fu) - 2);
	SE_WR(M_IRQ_EN, M_COMMON_EN | CMD_DONE);
	SE_WR(S_IRQ_EN, S_COMMON_EN | S_RX_EN);
	SE_WR(TX_WM, 0);
	SE_WR(UART_LOOPBACK, 0);
	SE_WR(TX_TRANS_CFG, 0);
	SE_WR(TX_PARITY, 0);
	SE_WR(RX_TRANS_CFG, 0);
	SE_WR(RX_PARITY, 0);
	SE_WR(TX_WORD_LEN, 8);
	SE_WR(RX_WORD_LEN, 8);
	SE_WR(TX_STOP_LEN, 0);
	qgu_set_flow_hw(true);
	if (qgu_set_clock(115200u) != 0) {
		printf("SWEET BTUART6: no clock for 115200 x %u\n", qgu.os);
		return false;
	}
	SE_WR(S_CMD0, UART_START);
	boolean_t st = qgu_lock();
	qgu.ring_head = qgu.ring_tail = 0;
	qgu.rx_masked = false;
	qgu.abort_rx = false;
	qgu_unlock(st);
	printf("SWEET BTUART6: SE6 at 115200 Bd (%u Hz / %u, os %u), RTS/CTS, FIFO %u\n",
	    qgu.src_hz, qgu.divider, qgu.os, qgu.depth);
	return true;
}

static void
qgu_irq_on(bool on)
{
	boolean_t st = qgu_lock();
	SE_WR(SE_IRQ_EN, on ? SE_IRQ_GENI : 0);
	qgu_unlock(st);
	if (on && !qgu.irq_attached) {
		qgu.irq_attached = (nami_kpi_irq_attach(SE6_INTID, NAMI_IRQ_LEVEL_HIGH, qgu_isr, NULL) == 0);
		if (!qgu.irq_attached) {
			printf("SWEET BTUART6: INTID %u attach failed, polling only\n", SE6_INTID);
		}
	} else if (qgu.irq_attached) {
		nami_kpi_irq_set_mask(SE6_INTID, !on);
	}
}

enum qgu_tx_wait_mode { QGU_WAIT_IDLE, QGU_WAIT_SPACE, QGU_WAIT_DRAIN };

static void
qgu_wait_tx(unsigned us, enum qgu_tx_wait_mode mode)
{
	if (!qgu.irq_attached) {
		(void)qgu_sleep(&qgu.tx_chan, us);
		return;
	}
	uint64_t dl;
	clock_interval_to_deadline(us, NSEC_PER_USEC, &dl);
	(void)assert_wait_deadline(&qgu.tx_chan, THREAD_UNINT, dl);
	boolean_t st = qgu_lock();
	bool ready;
	if (mode == QGU_WAIT_IDLE) {
		ready = (SE_RD(GENI_STATUS) & M_ACTIVE) == 0;
	} else if (mode == QGU_WAIT_DRAIN) {
		ready = (SE_RD(GENI_STATUS) & M_ACTIVE) == 0 && (SE_RD(TX_FIFO_STATUS) & 0x0fffffffu) == 0;
	} else {
		ready = (SE_RD(TX_FIFO_STATUS) & 0x0fffffffu) < qgu.depth || (SE_RD(GENI_STATUS) & M_ACTIVE) == 0;
		if (!ready) {
			SE_WR(TX_WM, qgu.depth / 2);
			SE_WR(M_IRQ_CLEAR, M_TX_WM_IRQ);
			SE_WR(M_IRQ_EN, SE_RD(M_IRQ_EN) | M_TX_WM_IRQ);
		}
	}
	qgu_unlock(st);
	if (ready) {
		(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	(void)thread_block(THREAD_CONTINUE_NULL);
}

int
qca6390_uart_open(void)
{
	lck_mtx_lock(&qgu_mtx);
	if (qgu.open) {
		lck_mtx_unlock(&qgu_mtx);
		return EBUSY;
	}
	qgu.hw_ok = qgu_hw_init();
	if (!qgu.hw_ok) {
		lck_mtx_unlock(&qgu_mtx);
		return ENXIO;
	}
	qgu_irq_on(true);
	qgu.open = true;
	lck_mtx_unlock(&qgu_mtx);
	return 0;
}

void
qca6390_uart_close(void)
{
	lck_mtx_lock(&qgu_mtx);
	if (qgu.open) {
		boolean_t st = qgu_lock();
		qgu.abort_rx = true;
		qgu_unlock(st);
		thread_wakeup(&qgu.rx_chan);
		if (qgu.hw_ok) {
			qgu_irq_on(false);
		}
		qgu.open = false;
	}
	lck_mtx_unlock(&qgu_mtx);
}

int
qca6390_uart_set_baud(uint32_t baud)
{
	lck_mtx_lock(&qgu_mtx);
	int r = qgu.open ? qgu_set_clock(baud) : ENXIO;
	lck_mtx_unlock(&qgu_mtx);
	return r;
}

int
qca6390_uart_set_os(uint32_t os)
{
	if (os != 16u && os != 32u) {
		return EINVAL;
	}
	lck_mtx_lock(&qgu_mtx);
	qgu.os = os;
	int r = qgu.open ? qgu_set_clock(qgu.baud) : 0;
	lck_mtx_unlock(&qgu_mtx);
	return r;
}

uint32_t
qca6390_uart_get_os(void)
{
	return qgu.os;
}

uint32_t
qca6390_uart_get_baud(void)
{
	return qgu.baud;
}

void
qca6390_uart_set_flow(bool rts_cts)
{
	lck_mtx_lock(&qgu_mtx);
	if (qgu.open) {
		qgu_set_flow_hw(rts_cts);
	}
	lck_mtx_unlock(&qgu_mtx);
}

int
qca6390_uart_drain(uint32_t ms)
{
	uint64_t end = 0;
	if (ms) {
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
	}
	for (;;) {
		if (!(SE_RD(GENI_STATUS) & M_ACTIVE) && !(SE_RD(TX_FIFO_STATUS) & 0x0fffffffu)) {
			return 0;
		}
		if (ms == 0 || mach_absolute_time() >= end) {
			return ETIMEDOUT;
		}
		qgu_wait_tx(1000, QGU_WAIT_DRAIN);
	}
}

void
qca6390_uart_flush(void)
{
	boolean_t st = qgu_lock();
	(void)qgu_drain_locked();
	qgu.ring_tail = qgu.ring_head;
	if (qgu.rx_masked) {
		SE_WR(S_IRQ_EN, SE_RD(S_IRQ_EN) | S_RX_EN);
		qgu.rx_masked = false;
	}
	qgu_unlock(st);
}

int
qca6390_uart_read(uint8_t *buf, unsigned cap, unsigned *n, unsigned ms, bool nonblock)
{
	uint64_t end = 0;
	if (ms) {
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
	}
	for (;;) {
		boolean_t st = qgu_lock();
		if (qgu.abort_rx) {
			qgu_unlock(st);
			return ESHUTDOWN;
		}
		(void)qgu_drain_locked();
		unsigned avail = qgu.ring_head - qgu.ring_tail;
		unsigned k = avail < cap ? avail : cap;
		for (unsigned i = 0; i < k; i++) {
			buf[i] = qgu_ring[qgu.ring_tail++ % SE6_RING];
		}
		if (k && qgu.rx_masked && SE6_RING - (qgu.ring_head - qgu.ring_tail) >= SE6_RING / 2) {
			SE_WR(S_IRQ_EN, SE_RD(S_IRQ_EN) | S_RX_EN);
			qgu.rx_masked = false;
		}
		qgu_unlock(st);
		if (k) {
			*n = k;
			return 0;
		}
		if (nonblock || (ms && mach_absolute_time() >= end)) {
			return EAGAIN;
		}
		if (qgu.irq_attached) {
			if (ms) {
				(void)assert_wait_deadline(&qgu.rx_chan, THREAD_UNINT, end);
			} else {
				(void)assert_wait(&qgu.rx_chan, THREAD_UNINT);
			}
			st = qgu_lock();
			(void)qgu_drain_locked();
			bool ready = (qgu.ring_head != qgu.ring_tail) || qgu.abort_rx;
			qgu_unlock(st);
			if (ready) {
				(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
				continue;
			}
			(void)thread_block(THREAD_CONTINUE_NULL);
		} else {
			(void)qgu_sleep(&qgu.rx_chan, 2000);
		}
	}
}

int
qca6390_uart_write(const uint8_t *b, unsigned n)
{
	uint64_t idle_dl;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &idle_dl);
	while (SE_RD(GENI_STATUS) & M_ACTIVE) {
		if (mach_absolute_time() >= idle_dl) {
			qgu.tx_timeouts++;
			qgu_cancel_tx();
			break;
		}
		qgu_wait_tx(1000, QGU_WAIT_IDLE);
	}
	boolean_t st = qgu_lock();
	SE_WR(M_IRQ_CLEAR, CMD_DONE | M_TX_WM_IRQ);
	SE_WR(TX_TRANS_LEN, n);
	SE_WR(M_CMD0, UART_START);
	qgu_unlock(st);
	unsigned off = 0;
	uint64_t stall_dl;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &stall_dl);
	while (off < n) {
		st = qgu_lock();
		uint32_t wc = SE_RD(TX_FIFO_STATUS) & 0x0fffffffu;
		unsigned space = wc < qgu.depth ? qgu.depth - wc : 0, before = off;
		while (space-- && off < n) {
			uint32_t w = 0;
			for (unsigned i = 0; i < 4 && off < n; i++) {
				w |= (uint32_t)b[off++] << (8 * i);
			}
			SE_WR(TX_FIFO, w);
		}
		if (off >= n) {
			SE_WR(M_IRQ_EN, SE_RD(M_IRQ_EN) & ~M_TX_WM_IRQ);
			SE_WR(TX_WM, 0);
		}
		qgu_unlock(st);
		if (off < n) {
			if (off != before) {
				clock_interval_to_deadline(1000, NSEC_PER_MSEC, &stall_dl);
			} else if (mach_absolute_time() >= stall_dl) {
				qgu.tx_timeouts++;
				qgu_cancel_tx();
				return ETIMEDOUT;
			}
			qgu_wait_tx(2000, QGU_WAIT_SPACE);
		}
	}
	qgu.tx_bytes += n;
	return 0;
}

int
qca6390_uart_sw_ctrl(void)
{
	if (!qgu.sw_ctrl_ok) {
		return -1;
	}
	return (int)nami_tlmm_gpio_read(SE6_PIN_SWCTRL);
}

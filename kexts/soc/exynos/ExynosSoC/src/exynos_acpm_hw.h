/*
 * exynos_acpm_hw.h — Pure-C dual-compilable Samsung Exynos / Google Tensor
 * (GS101/GS201) ACPM shared-SRAM + mailbox IPC engine (SYS-85).
 *
 * Single source of truth for ACPM mailbox MMIO doorbells (INTGR1/INTCR0),
 * shared-SRAM initdata + channel descriptor parsing & strict bounds checking,
 * per-channel locking hooks, 6-bit sequence numbering, ring wrap-around,
 * pre-transfer + in-flight stale TX draining, configurable timeouts, and
 * `core/nami_mbox.h` (`struct nami_mbox_ops`) adapter callbacks.
 *
 * Dual-compiles in portable XNU kexts (C11), host ASan+UBSan unit tests (C11),
 * and C++20 header checks (zero kernel-private headers or heap allocations).
 */
#ifndef _EXYNOS_ACPM_HW_H_
#define _EXYNOS_ACPM_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#include "nami_mbox.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. GS101 / GS201 ACPM Mailbox & Shared-SRAM Hardware Constants
 * ========================================================================== */

#define EXYNOS_ACPM_SRAM_DEFAULT_SIZE     0x48000u
#define EXYNOS_ACPM_INITDATA_DEFAULT_OFF  0x0A000u
#define EXYNOS_ACPM_MBOX_SIZE             0x01000u

/* Mailbox doorbell registers (W1C / W1S per-channel bitmask `1u << ch`). */
#define EXYNOS_ACPM_MBOX_INTCR0           0x0024u /* Clear APM->AP IRQ */
#define EXYNOS_ACPM_MBOX_INTGR1           0x0040u /* Trigger AP->APM IRQ */

/* Shared-SRAM initdata header offsets. */
#define EXYNOS_ACPM_INIT_CH_TAB_OFF       0x0008u
#define EXYNOS_ACPM_INIT_AP_MAX_OFF       0x0018u

/* Per-channel descriptor layout in shared SRAM (stride = 0x48 B). */
#define EXYNOS_ACPM_DESC_STRIDE           0x0048u
#define EXYNOS_ACPM_DESC_ID_OFF           0x0000u
#define EXYNOS_ACPM_DESC_TYPE_OFF         0x000Cu
#define EXYNOS_ACPM_DESC_RX_REAR_OFF      0x0010u /* APM RX (AP->APM) rear index off */
#define EXYNOS_ACPM_DESC_RX_FRONT_OFF     0x0014u /* APM RX (AP->APM) front index off */
#define EXYNOS_ACPM_DESC_RX_BASE_OFF      0x0018u /* APM RX (AP->APM) ring base off */
#define EXYNOS_ACPM_DESC_TX_REAR_OFF      0x0028u /* APM TX (APM->AP) rear index off */
#define EXYNOS_ACPM_DESC_TX_FRONT_OFF     0x002Cu /* APM TX (APM->AP) front index off */
#define EXYNOS_ACPM_DESC_TX_BASE_OFF      0x0030u /* APM TX (APM->AP) ring base off */
#define EXYNOS_ACPM_DESC_Q_LEN_OFF        0x0034u
#define EXYNOS_ACPM_DESC_Q_ELEM_OFF       0x0038u

/* 6-bit non-zero sequence number stamped in cmd[0][21:16]. */
#define EXYNOS_ACPM_SEQ_SHIFT             16u
#define EXYNOS_ACPM_SEQ_MASK              0x3Fu

#define EXYNOS_ACPM_MAX_CHANNELS          32u
#define EXYNOS_ACPM_MAX_HANDLES           32u
#define EXYNOS_ACPM_MSG_WORDS             4u
#define EXYNOS_ACPM_MSG_BYTES             (EXYNOS_ACPM_MSG_WORDS * sizeof(uint32_t))
#define EXYNOS_ACPM_DEFAULT_TIMEOUT_MS    50u
#define EXYNOS_ACPM_MAX_TIMEOUT_MS        5000u

/* ==========================================================================
 * 2. Provider State, I/O Callbacks, and Descriptor Types
 * ========================================================================== */

enum exynos_acpm_io_space {
	EXYNOS_ACPM_SPACE_MBOX = 0,
	EXYNOS_ACPM_SPACE_SRAM = 1,
};

struct exynos_acpm_hw_ops {
	uint32_t (*rd32)(void *io_ctx, uint32_t space, uint32_t off);
	void     (*wr32)(void *io_ctx, uint32_t space, uint32_t off, uint32_t val);
	void     (*delay_us)(void *io_ctx, uint32_t us);
	void     (*prov_lock)(void *io_ctx);                /* optional: handle table lock */
	void     (*prov_unlock)(void *io_ctx);              /* optional */
	void     (*ch_lock)(void *io_ctx, uint32_t ch);     /* optional: per-channel mutex */
	void     (*ch_unlock)(void *io_ctx, uint32_t ch);   /* optional */
};

struct exynos_acpm_ch_desc {
	uint32_t ch;
	uint32_t q_len;
	uint32_t q_elem;
	uint32_t rx_rear_off;
	uint32_t rx_front_off;
	uint32_t rx_base;
	uint32_t tx_rear_off;
	uint32_t tx_front_off;
	uint32_t tx_base;
};

struct exynos_acpm_ch_state {
	uint32_t seq;
	uint32_t xfer_ok;
	uint32_t xfer_err;
	uint32_t xfer_timeout;
	uint32_t stale_drained;
};

struct exynos_acpm_handle {
	bool              used;
	uint32_t          ch;
	nami_mbox_rx_fn_t rx_cb;
	void             *rx_arg;
};

struct exynos_acpm_dev {
	bool                         ready;
	uint32_t                     sram_size;
	uint32_t                     initdata_off;
	const struct exynos_acpm_hw_ops *ops;
	void                        *io_ctx;
	struct exynos_acpm_ch_state  chs[EXYNOS_ACPM_MAX_CHANNELS];
	struct exynos_acpm_handle    handles[EXYNOS_ACPM_MAX_HANDLES];
};

static inline void
exynos_acpm_dev_init(struct exynos_acpm_dev *dev, const struct exynos_acpm_hw_ops *ops,
    void *io_ctx, uint32_t sram_size, uint32_t initdata_off)
{
	if (dev == NULL) {
		return;
	}
	memset(dev, 0, sizeof(*dev));
	dev->ops          = ops;
	dev->io_ctx       = io_ctx;
	dev->sram_size    = sram_size;
	dev->initdata_off = initdata_off;
	for (uint32_t i = 0u; i < EXYNOS_ACPM_MAX_CHANNELS; i++) {
		dev->chs[i].seq = 1u;
	}
	dev->ready = (ops != NULL && ops->rd32 != NULL && ops->wr32 != NULL &&
	    (initdata_off & 3u) == 0u &&
	    initdata_off <= sram_size && (sram_size - initdata_off) >= 0x20u);
}

/* ==========================================================================
 * 3. Channel Name Parsing & Strict Descriptor Bounds Validation
 * ========================================================================== */

/*
 * Parse `"acpm:<N>"` (`N` in 0..31) into `*ch_out`.
 * Rejects any other name so non-ACPM mailbox controllers are never hijacked.
 */
static inline bool
exynos_acpm_parse_chan_name(const char *name, uint32_t *ch_out)
{
	if (name == NULL || strncmp(name, "acpm:", 5u) != 0) {
		return false;
	}
	const char *p = name + 5u;
	if (*p < '0' || *p > '9') {
		return false;
	}
	uint32_t val = 0u;
	while (*p >= '0' && *p <= '9') {
		val = val * 10u + (uint32_t)(*p - '0');
		if (val >= EXYNOS_ACPM_MAX_CHANNELS) {
			return false;
		}
		p++;
	}
	if (*p != '\0') {
		return false;
	}
	if (ch_out != NULL) {
		*ch_out = val;
	}
	return true;
}

/*
 * Locate and strictly validate channel `ch`'s SRAM queue descriptor.
 * Returns 0 on success, ENODEV if controller not ready, EINVAL for bad `ch`,
 * ENOENT if `ch` is absent from APM's table, or EIO if any offset/length is OOB.
 */
static inline int
exynos_acpm_hw_read_desc(const struct exynos_acpm_dev *dev, uint32_t ch,
    struct exynos_acpm_ch_desc *out)
{
	if (dev == NULL || !dev->ready || dev->ops == NULL ||
	    dev->ops->rd32 == NULL || out == NULL) {
		return ENODEV;
	}
	if (ch >= EXYNOS_ACPM_MAX_CHANNELS) {
		return EINVAL;
	}
	if ((dev->initdata_off & 3u) != 0u ||
	    dev->initdata_off > dev->sram_size ||
	    (dev->sram_size - dev->initdata_off) < 0x20u) {
		return EIO;
	}

	uint32_t ch_tab = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM,
	    dev->initdata_off + EXYNOS_ACPM_INIT_CH_TAB_OFF);
	uint32_t ap_max = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM,
	    dev->initdata_off + EXYNOS_ACPM_INIT_AP_MAX_OFF);
	if (ap_max == 0u || ap_max > EXYNOS_ACPM_MAX_CHANNELS || (ch_tab & 3u) != 0u ||
	    (uint64_t)ch_tab + (uint64_t)ap_max * EXYNOS_ACPM_DESC_STRIDE > dev->sram_size) {
		return EIO;
	}

	uint32_t desc_off = 0u;
	bool found = false;
	for (uint32_t i = 0u; i < ap_max; i++) {
		uint32_t cand = ch_tab + i * EXYNOS_ACPM_DESC_STRIDE;
		if (dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM,
		    cand + EXYNOS_ACPM_DESC_ID_OFF) == ch) {
			desc_off = cand;
			found = true;
			break;
		}
	}
	if (!found) {
		return ENOENT;
	}

	uint32_t dtype  = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_TYPE_OFF);
	uint32_t q_len  = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_Q_LEN_OFF);
	uint32_t q_elem = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_Q_ELEM_OFF);
	if (dtype != 1u || q_len < 3u || q_len > 256u || (q_elem != 4u && q_elem != 16u)) {
		return EIO;
	}

	uint32_t rx_rear_off  = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_RX_REAR_OFF);
	uint32_t rx_front_off = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_RX_FRONT_OFF);
	uint32_t rx_base      = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_RX_BASE_OFF);
	uint32_t tx_rear_off  = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_TX_REAR_OFF);
	uint32_t tx_front_off = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_TX_FRONT_OFF);
	uint32_t tx_base      = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc_off + EXYNOS_ACPM_DESC_TX_BASE_OFF);

	uint64_t q_bytes = (uint64_t)q_len * EXYNOS_ACPM_MSG_BYTES;
	if ((rx_rear_off & 3u) != 0u || (rx_front_off & 3u) != 0u ||
	    (tx_rear_off & 3u) != 0u || (tx_front_off & 3u) != 0u ||
	    (rx_base & 3u) != 0u || (tx_base & 3u) != 0u ||
	    (uint64_t)rx_rear_off + 4u > dev->sram_size ||
	    (uint64_t)rx_front_off + 4u > dev->sram_size ||
	    (uint64_t)tx_rear_off + 4u > dev->sram_size ||
	    (uint64_t)tx_front_off + 4u > dev->sram_size ||
	    (uint64_t)rx_base + q_bytes > dev->sram_size ||
	    (uint64_t)tx_base + q_bytes > dev->sram_size) {
		return EIO;
	}

	out->ch           = ch;
	out->q_len        = q_len;
	out->q_elem       = q_elem;
	out->rx_rear_off  = rx_rear_off;
	out->rx_front_off = rx_front_off;
	out->rx_base      = rx_base;
	out->tx_rear_off  = tx_rear_off;
	out->tx_front_off = tx_front_off;
	out->tx_base      = tx_base;
	return 0;
}

/* ==========================================================================
 * 4. Polled Synchronous 4-Word Transfer (Per-Channel Locked, Stale Drain)
 * ========================================================================== */

static inline int
exynos_acpm_hw_xfer_locked(struct exynos_acpm_dev *dev, uint32_t ch,
    const uint32_t tx_cmd[4], uint32_t rx_cmd_out[4], uint32_t timeout_ms)
{
	struct exynos_acpm_ch_state *st = &dev->chs[ch];
	struct exynos_acpm_ch_desc desc;
	int err = exynos_acpm_hw_read_desc(dev, ch, &desc);
	if (err != 0) {
		st->xfer_err++;
		return err;
	}

	uint32_t rx_rear  = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.rx_rear_off);
	uint32_t rx_front = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.rx_front_off);
	uint32_t tx_rear  = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.tx_rear_off);
	uint32_t tx_front = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.tx_front_off);
	if (rx_rear >= desc.q_len || rx_front >= desc.q_len ||
	    tx_rear >= desc.q_len || tx_front >= desc.q_len) {
		st->xfer_err++;
		return EIO;
	}

	/*
	 * Under the per-channel mutex no other AP caller is in flight, so any
	 * unread TX slots (left over from ABL or an earlier timeout) are stale.
	 * Drain them before posting the new request (kernel.md L69).
	 */
	if (tx_front != tx_rear) {
		uint32_t skipped = (tx_front + desc.q_len - tx_rear) % desc.q_len;
		st->stale_drained += skipped;
		tx_rear = tx_front;
		dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.tx_rear_off, tx_rear);
		dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_MBOX, EXYNOS_ACPM_MBOX_INTCR0,
		    1u << ch);
	}

	uint32_t next_front = (rx_front + 1u) % desc.q_len;
	if (next_front == rx_rear) {
		st->xfer_err++;
		return EBUSY;
	}

	uint32_t seq = (st->seq++ & EXYNOS_ACPM_SEQ_MASK);
	if (seq == 0u) {
		seq = 1u;
		st->seq = 2u;
	}

	uint32_t req[EXYNOS_ACPM_MSG_WORDS] = { tx_cmd[0], tx_cmd[1], tx_cmd[2], tx_cmd[3] };
	req[0] = (req[0] & ~(EXYNOS_ACPM_SEQ_MASK << EXYNOS_ACPM_SEQ_SHIFT)) |
	    (seq << EXYNOS_ACPM_SEQ_SHIFT);

	for (uint32_t i = 0u; i < EXYNOS_ACPM_MSG_WORDS; i++) {
		dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM,
		    desc.rx_base + rx_front * EXYNOS_ACPM_MSG_BYTES + i * 4u, req[i]);
	}
	dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.rx_front_off, next_front);
	dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_MBOX, EXYNOS_ACPM_MBOX_INTGR1,
	    1u << ch);

	uint32_t tmo_ms = (timeout_ms == 0u) ? EXYNOS_ACPM_DEFAULT_TIMEOUT_MS : timeout_ms;
	if (tmo_ms > EXYNOS_ACPM_MAX_TIMEOUT_MS) {
		tmo_ms = EXYNOS_ACPM_MAX_TIMEOUT_MS;
	}
	uint32_t limit_us = tmo_ms * 1000u;

	for (uint32_t tries = 0u; tries < limit_us; tries++) {
		uint32_t cur_front = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.tx_front_off);
		uint32_t drained = 0u;
		while (cur_front < desc.q_len && cur_front != tx_rear && drained < desc.q_len) {
			uint32_t slot = tx_rear;
			uint32_t rep[EXYNOS_ACPM_MSG_WORDS];
			for (uint32_t i = 0u; i < EXYNOS_ACPM_MSG_WORDS; i++) {
				rep[i] = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM,
				    desc.tx_base + slot * EXYNOS_ACPM_MSG_BYTES + i * 4u);
			}
			tx_rear = (slot + 1u) % desc.q_len;
			dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.tx_rear_off, tx_rear);
			dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_MBOX, EXYNOS_ACPM_MBOX_INTCR0,
			    1u << ch);
			drained++;

			uint32_t rseq = (rep[0] >> EXYNOS_ACPM_SEQ_SHIFT) & EXYNOS_ACPM_SEQ_MASK;
			if (rseq == seq || rseq == 0u) {
				if (rx_cmd_out != NULL) {
					for (uint32_t i = 0u; i < EXYNOS_ACPM_MSG_WORDS; i++) {
						rx_cmd_out[i] = rep[i];
					}
				}
				st->xfer_ok++;
				return 0;
			}
			/* Late reply with a stale non-zero seq: discard and keep polling. */
			st->stale_drained++;
			cur_front = dev->ops->rd32(dev->io_ctx, EXYNOS_ACPM_SPACE_SRAM, desc.tx_front_off);
		}
		if (dev->ops->delay_us != NULL) {
			dev->ops->delay_us(dev->io_ctx, 1u);
		}
	}

	st->xfer_timeout++;
	st->xfer_err++;
	return ETIMEDOUT;
}

static inline int
exynos_acpm_hw_xfer(struct exynos_acpm_dev *dev, uint32_t ch,
    const uint32_t tx_cmd[4], uint32_t rx_cmd_out[4], uint32_t timeout_ms)
{
	if (dev == NULL || !dev->ready || dev->ops == NULL ||
	    dev->ops->rd32 == NULL || dev->ops->wr32 == NULL) {
		return ENODEV;
	}
	if (ch >= EXYNOS_ACPM_MAX_CHANNELS || tx_cmd == NULL) {
		return EINVAL;
	}

	if (dev->ops->ch_lock != NULL) {
		dev->ops->ch_lock(dev->io_ctx, ch);
	}
	int err = exynos_acpm_hw_xfer_locked(dev, ch, tx_cmd, rx_cmd_out, timeout_ms);
	if (dev->ops->ch_unlock != NULL) {
		dev->ops->ch_unlock(dev->io_ctx, ch);
	}
	return err;
}

/* ==========================================================================
 * 5. `struct nami_mbox_ops` Adapter Callbacks
 * ========================================================================== */

static inline void *
exynos_acpm_mbox_open_cb(void *ctx, uint32_t client_id, uint32_t signal_id,
    const char *chan_name, nami_mbox_rx_fn_t rx_cb, void *rx_arg)
{
	struct exynos_acpm_dev *dev = (struct exynos_acpm_dev *)ctx;
	(void)client_id;
	if (dev == NULL || !dev->ready) {
		return NULL;
	}

	uint32_t ch = 0u;
	if (chan_name != NULL) {
		if (!exynos_acpm_parse_chan_name(chan_name, &ch)) {
			return NULL;
		}
	} else {
		if (signal_id >= EXYNOS_ACPM_MAX_CHANNELS) {
			return NULL;
		}
		ch = signal_id;
	}

	struct exynos_acpm_ch_desc desc;
	if (exynos_acpm_hw_read_desc(dev, ch, &desc) != 0) {
		return NULL;
	}

	if (dev->ops->prov_lock != NULL) {
		dev->ops->prov_lock(dev->io_ctx);
	}
	struct exynos_acpm_handle *h = NULL;
	for (uint32_t i = 0u; i < EXYNOS_ACPM_MAX_HANDLES; i++) {
		if (!dev->handles[i].used) {
			dev->handles[i].used   = true;
			dev->handles[i].ch     = ch;
			dev->handles[i].rx_cb  = rx_cb;
			dev->handles[i].rx_arg = rx_arg;
			h = &dev->handles[i];
			break;
		}
	}
	if (dev->ops->prov_unlock != NULL) {
		dev->ops->prov_unlock(dev->io_ctx);
	}
	return h;
}

static inline void
exynos_acpm_mbox_close_cb(void *ctx, void *chan_priv)
{
	struct exynos_acpm_dev *dev = (struct exynos_acpm_dev *)ctx;
	struct exynos_acpm_handle *h = (struct exynos_acpm_handle *)chan_priv;
	if (dev == NULL || h == NULL) {
		return;
	}
	if (dev->ops != NULL && dev->ops->prov_lock != NULL) {
		dev->ops->prov_lock(dev->io_ctx);
	}
	h->used   = false;
	h->ch     = 0u;
	h->rx_cb  = NULL;
	h->rx_arg = NULL;
	if (dev->ops != NULL && dev->ops->prov_unlock != NULL) {
		dev->ops->prov_unlock(dev->io_ctx);
	}
}

static inline bool
exynos_acpm_mbox_ready_cb(void *ctx, void *chan_priv)
{
	const struct exynos_acpm_dev *dev = (const struct exynos_acpm_dev *)ctx;
	const struct exynos_acpm_handle *h = (const struct exynos_acpm_handle *)chan_priv;
	if (dev == NULL || !dev->ready || h == NULL || !h->used) {
		return false;
	}
	struct exynos_acpm_ch_desc desc;
	return exynos_acpm_hw_read_desc(dev, h->ch, &desc) == 0;
}

static inline int
exynos_acpm_mbox_xfer_cb(void *ctx, void *chan_priv,
    const void *tx_msg, size_t tx_len,
    void *rx_buf, size_t rx_cap, size_t *rx_len_out, uint32_t timeout_ms)
{
	struct exynos_acpm_dev *dev = (struct exynos_acpm_dev *)ctx;
	struct exynos_acpm_handle *h = (struct exynos_acpm_handle *)chan_priv;
	if (dev == NULL || !dev->ready || h == NULL || !h->used) {
		return ENODEV;
	}
	if (tx_msg == NULL || tx_len != EXYNOS_ACPM_MSG_BYTES) {
		return EINVAL;
	}
	if (rx_buf != NULL && rx_cap < EXYNOS_ACPM_MSG_BYTES) {
		return EMSGSIZE;
	}

	uint32_t tx_cmd[EXYNOS_ACPM_MSG_WORDS];
	uint32_t rep[EXYNOS_ACPM_MSG_WORDS] = { 0u, 0u, 0u, 0u };
	memcpy(tx_cmd, tx_msg, sizeof(tx_cmd));

	int err = exynos_acpm_hw_xfer(dev, h->ch, tx_cmd, rep, timeout_ms);
	if (err != 0) {
		return err;
	}
	if (rx_buf != NULL) {
		memcpy(rx_buf, rep, sizeof(rep));
		if (rx_len_out != NULL) {
			*rx_len_out = EXYNOS_ACPM_MSG_BYTES;
		}
	}
	return 0;
}

static inline int
exynos_acpm_mbox_send_cb(void *ctx, void *chan_priv,
    const void *msg, size_t len, uint32_t timeout_ms)
{
	struct exynos_acpm_dev *dev = (struct exynos_acpm_dev *)ctx;
	struct exynos_acpm_handle *h = (struct exynos_acpm_handle *)chan_priv;
	if (dev == NULL || !dev->ready || h == NULL || !h->used) {
		return ENODEV;
	}

	/* Doorbell-only ring (`nami_mbox_ring`). */
	if (msg == NULL && len == 0u) {
		if (dev->ops->ch_lock != NULL) {
			dev->ops->ch_lock(dev->io_ctx, h->ch);
		}
		dev->ops->wr32(dev->io_ctx, EXYNOS_ACPM_SPACE_MBOX,
		    EXYNOS_ACPM_MBOX_INTGR1, 1u << h->ch);
		if (dev->ops->ch_unlock != NULL) {
			dev->ops->ch_unlock(dev->io_ctx, h->ch);
		}
		return 0;
	}

	if (msg == NULL || len != EXYNOS_ACPM_MSG_BYTES) {
		return EINVAL;
	}

	uint32_t tx_cmd[EXYNOS_ACPM_MSG_WORDS];
	uint32_t rep[EXYNOS_ACPM_MSG_WORDS] = { 0u, 0u, 0u, 0u };
	memcpy(tx_cmd, msg, sizeof(tx_cmd));

	int err = exynos_acpm_hw_xfer(dev, h->ch, tx_cmd, rep, timeout_ms);
	if (err == 0 && h->rx_cb != NULL) {
		h->rx_cb(h->rx_arg, rep, sizeof(rep));
	}
	return err;
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_ACPM_HW_H_ */

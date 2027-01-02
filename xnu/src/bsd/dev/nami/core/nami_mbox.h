/*
 * nami_mbox.h — Vendor-neutral hardware mailbox / doorbell broker in core/ (SYS-70).
 *
 * Decouples drivers from vendor IPC/doorbell controllers (Qualcomm IPCC / QMP /
 * APCS IPC, Samsung Exynos/Tensor ACPM / MBOX, ARM MHU).
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies.
 */
#ifndef _NAMI_MBOX_H_
#define _NAMI_MBOX_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_MBOX_OPS_ABI_VERSION 1u

typedef struct nami_mbox_chan nami_mbox_chan_t;
typedef void (*nami_mbox_rx_fn_t)(void *arg, const void *msg, size_t len);

struct nami_mbox_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void *(*open)(void *ctx, uint32_t client_id, uint32_t signal_id,
	          const char *chan_name, nami_mbox_rx_fn_t rx_cb, void *rx_arg);
	void  (*close)(void *ctx, void *chan_priv);                         /* optional */
	int   (*send)(void *ctx, void *chan_priv, const void *msg, size_t len,
	          uint32_t timeout_ms);
	bool  (*ready)(void *ctx, void *chan_priv);                         /* optional; default true */
	/*
	 * Optional synchronous request/reply transfer (SYS-85).
	 * Sends `tx_msg` (`tx_len` bytes) and waits up to `timeout_ms` for the
	 * matching reply, writing up to `rx_cap` bytes to `rx_buf` and storing
	 * the reply length in `*rx_len_out` (if non-NULL). Providers serialize
	 * concurrent callers on the same channel internally. Older providers
	 * compiled without this trailing slot adopt as NULL -> ENOTSUP.
	 */
	int   (*xfer)(void *ctx, void *chan_priv,
	          const void *tx_msg, size_t tx_len,
	          void *rx_buf, size_t rx_cap, size_t *rx_len_out,
	          uint32_t timeout_ms);
};

int               nami_mbox_register(const struct nami_mbox_ops *ops);
int               nami_mbox_register_provider(const struct nami_mbox_ops *ops, void *ctx,
                      uint32_t fdt_phandle);
int               nami_mbox_register_controller(const struct nami_mbox_ops *ops, void *ctx,
                      uint64_t ctrl_pa, uint32_t fdt_phandle);
nami_mbox_chan_t *nami_mbox_open(uint32_t ctrl_phandle, uint32_t client_id, uint32_t signal_id,
                      nami_mbox_rx_fn_t rx_cb, void *rx_arg);
nami_mbox_chan_t *nami_mbox_open_by_pa(uint64_t ctrl_pa, uint32_t client_id, uint32_t signal_id,
                      nami_mbox_rx_fn_t rx_cb, void *rx_arg);
nami_mbox_chan_t *nami_mbox_open_by_name(const char *chan_name,
                      nami_mbox_rx_fn_t rx_cb, void *rx_arg);
void              nami_mbox_close(nami_mbox_chan_t *chan);
int               nami_mbox_send(nami_mbox_chan_t *chan, const void *msg, size_t len,
                      uint32_t timeout_ms);
int               nami_mbox_xfer(nami_mbox_chan_t *chan,
                      const void *tx_msg, size_t tx_len,
                      void *rx_buf, size_t rx_cap, size_t *rx_len_out,
                      uint32_t timeout_ms);
int               nami_mbox_ring(nami_mbox_chan_t *chan);
bool              nami_mbox_ready(nami_mbox_chan_t *chan);

#ifndef KERNEL
void nami_mbox_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_MBOX_H_ */

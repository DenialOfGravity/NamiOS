/*
 * NamiOS baseband driver interface (SYS-12 step 5).
 *
 * Modem transport drivers (qcom/sweet_bb.c + sweet_qmux.c) register their ops
 * once at startup (rank 185, before core/sweet_abp.c at rank 190). Core
 * AppleBasebandPCI stand-in (sweet_abp.c) and cellular ifnet (sweet_pdp.c)
 * query flags and forward QMUX frames through these helpers; when no baseband
 * driver is present, flags() returns 0 and c2w() is a no-op.
 */
#ifndef _NAMI_BASEBAND_H_
#define _NAMI_BASEBAND_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_BB_LINK      0x01u
#define NAMI_BB_QMUX      0x02u
#define NAMI_BB_SVC       0x04u
#define NAMI_BB_BOOT      0x08u
#define NAMI_BB_DATA      0x10u
#define NAMI_BB_REALBOOT  0x40u

struct nami_bb_ops {
	uint32_t (*flags)(void);
	void     (*c2w)(unsigned pipe, uint32_t sess, unsigned type, const void *data, uint32_t len);
	int      (*link_state)(void);
};

void     nami_bb_register(const struct nami_bb_ops *ops);
uint32_t nami_bb_flags(void);
void     nami_bb_c2w(unsigned pipe, uint32_t sess, unsigned type, const void *data, uint32_t len);
int      nami_bb_link_state(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_BASEBAND_H_ */

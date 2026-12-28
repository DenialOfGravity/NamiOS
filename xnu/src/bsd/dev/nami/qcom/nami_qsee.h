/*
 * Historical header superseded in SYS-64.
 *
 * Trusted application access (load, lookup, invoke with buffers and virtual
 * file callbacks, stats) moved to the chip-neutral interface in
 * core/nami_touchid.h (`struct nami_ta_ops`, `nami_ta_*`), registered by
 * qcom/nami_qsee.c.  FPC TA protocol helpers live inside periph/nami_fpcd.c.
 */
#ifndef _NAMI_QSEE_H_
#define _NAMI_QSEE_H_

#include "nami_touchid.h"

#endif /* _NAMI_QSEE_H_ */

/*
 * NamiOS RPMh vote hook for core/sweet_pmem.c bring-up ioctls (SYS-12 step 5).
 */
#ifndef _NAMI_PMEM_H_
#define _NAMI_PMEM_H_

#include <stdint.h>

typedef int (*nami_rpmh_vote_fn)(unsigned client, const char *res, unsigned n,
    const uint32_t *offsets, const uint32_t *values);

void nami_pmem_register_rpmh(nami_rpmh_vote_fn fn);

#endif /* _NAMI_PMEM_H_ */

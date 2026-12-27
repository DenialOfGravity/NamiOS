/*
 * NamiOS Touch ID / QSEE / RPMB driver interfaces (SYS-12 step 6).
 *
 * Used by general iokit/SweetMesa.cpp; registered by periph/sweet_fpcd.c,
 * qcom/sweet_qsee.c, and qcom/sweet_ufs.c.
 */
#ifndef _NAMI_TOUCHID_H_
#define _NAMI_TOUCHID_H_

#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_FPCD_OPS_ABI_VERSION    1u
#define NAMI_QSEE_FS_OPS_ABI_VERSION 1u

struct nami_fpcd_ops {
	NAMI_ABI_HEADER;
	void (*boot_start)(void);
	int  (*is_active)(void);
};

struct nami_qsee_fs_ops {
	NAMI_ABI_HEADER;
	int (*read_file)(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
	int (*write_file)(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
};

int  nami_fpcd_register(const struct nami_fpcd_ops *ops);
int  nami_qsee_fs_register(const struct nami_qsee_fs_ops *ops);
void nami_touchid_register_rpmb_kset(int (*fn)(int value));
void nami_touchid_register_fpc_kset(int (*fn)(int value));

void nami_fpcd_boot_start(void);
int  nami_fpcd_is_active(void);
int  nami_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
int  nami_qsee_write_file(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
int  nami_touchid_rpmb_kset(int value);
int  nami_touchid_fpc_kset(int value);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_TOUCHID_H_ */

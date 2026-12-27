#pragma once
#include <stdint.h>

void bs_select(const char *fdt_compat, uint32_t fdt_compat_len, const char *fdt_model);
const char *bs_fish_id(void);
void bs_start(void);			/* selected device fish and "NamiOS" */
void bs_error(const char *why);		/* dead fish, the reason, the end of the log */

#pragma once
#include <stdint.h>

/* Initialize Qualcomm SPMI PMIC arbiter (v5/v7) from FDT bases. Returns 0 on success. */
int spmi_init(uintptr_t core, uintptr_t chnls, uintptr_t obs, uintptr_t cnfg, uint32_t ee);
int spmi_read(uint32_t sid, uint32_t addr, uint8_t *out);
int spmi_write(uint32_t sid, uint32_t addr, uint8_t val);

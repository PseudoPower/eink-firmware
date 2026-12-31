#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "drivers/bus/power_i2c.h"
#include "drivers/power/bsp_power_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BQ27220_I2C_ADDR 0x55

bool bq27220_configure(const power_i2c_t *bus, uint16_t design_mah, const bsp_bq27220_nvs_hooks_t *nvs);
bool bq27220_read_sample(const power_i2c_t *bus, uint16_t design_mah, bsp_bq27220_sample_t *out_sample);
const bsp_bq27220_ops_t *bq27220_get_ops(void);

#ifdef __cplusplus
}
#endif

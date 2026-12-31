#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "drivers/bus/power_i2c.h"
#include "drivers/power/bsp_power_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CX2271_I2C_ADDR 0x18

const bsp_cx2271_ops_t *cx2271_get_ops(uint16_t sense_milliohm);

#ifdef __cplusplus
}
#endif

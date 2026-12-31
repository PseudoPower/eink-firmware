/**
 * @brief CX25601N 充电 IC（I2C）纯硬件驱动接口
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "drivers/bus/power_i2c.h"
#include "drivers/power/bsp_power_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CX25601N_I2C_ADDR 0x6B  // 7-bit I2C 地址

#define CX25601N_ICHG_MIN_MA 80    // 充电电流下限 (mA)
#define CX25601N_ICHG_MAX_MA 3040  // 充电电流上限 (mA)
#define CX25601N_ICHG_STEP_MA 80   // 充电电流步进 (mA)

#define CX25601N_IINDPM_MIN_MA 100   // 输入限流下限 (mA)
#define CX25601N_IINDPM_MAX_MA 3000  // 输入限流上限 (mA)
#define CX25601N_IINDPM_STEP_MA 20   // 输入限流步进 (mA)

#define CX25601N_UV_SHUTDOWN_MV 3100 // 无外部输入时的欠压关机阈值

#define CX25601N_VREG_MIN_MV 3840  // 充电截止电压下限 (mV)
#define CX25601N_VREG_MAX_MV 4800  // 充电截止电压上限 (mV)
#define CX25601N_VREG_STEP_MV 10   // 充电截止电压步进 (mV)

#define CX25601N_VOTG_MIN_MV 3840  // OTG 输出电压下限 (mV)
#define CX25601N_VOTG_MAX_MV 5280  // OTG 输出电压上限 (mV)
#define CX25601N_VOTG_STEP_MV 80   // OTG 输出电压步进 (mV)

#define CX25601N_IOTG_MIN_MA 100   // OTG 输出电流下限 (mA)
#define CX25601N_IOTG_MAX_MA 1200  // OTG 输出电流上限 (mA)
#define CX25601N_IOTG_STEP_MA 20   // OTG 输出电流步进 (mA)

#define CX25601N_OTG_DEFAULT_MV 5040  // OTG 默认约 5.04 V
#define CX25601N_OTG_DEFAULT_MA 1000  // OTG 默认约 1 A

#define CX25601N_CHG_STAT_NOT 0     // 未充电/终止
#define CX25601N_CHG_STAT_CC 1      // 涓流/预充/CC
#define CX25601N_CHG_STAT_CV 2      // 恒压降流
#define CX25601N_CHG_STAT_TOPOFF 3  // Top-off

esp_err_t cx25601n_init(const power_i2c_t* bus);
bool cx25601n_is_ready(void);
void cx25601n_vreg_suspend_for_sleep(void);
void cx25601n_vreg_resume_after_sleep(void);
esp_err_t cx25601n_enable_charge(bool enable);
esp_err_t cx25601n_is_charge_enabled(bool* enabled);
esp_err_t cx25601n_enable_otg(bool enable);
esp_err_t cx25601n_is_otg_enabled(bool* enabled);
esp_err_t cx25601n_set_ichg_ma(uint32_t ma);
esp_err_t cx25601n_get_ichg_ma(uint32_t* ma);
esp_err_t cx25601n_set_iindpm_ma(uint32_t ma);
esp_err_t cx25601n_get_iindpm_ma(uint32_t* ma);
esp_err_t cx25601n_set_vreg_mv(uint32_t mv);
esp_err_t cx25601n_get_vreg_mv(uint32_t* mv);
esp_err_t cx25601n_get_chrg_stat(uint8_t* stat);
esp_err_t cx25601n_get_vbus_stat(uint8_t* stat);
esp_err_t cx25601n_read_reg(uint8_t reg, uint8_t* val);
esp_err_t cx25601n_enter_batfet_shutdown(void);
const char* cx25601n_chrg_stat_str(uint8_t stat);
const char* cx25601n_vbus_stat_str(uint8_t stat);

const bsp_charger_ops_t* cx25601n_get_ops(void);

#ifdef __cplusplus
}
#endif

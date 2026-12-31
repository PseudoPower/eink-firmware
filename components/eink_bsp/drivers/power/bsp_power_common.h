#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <driver/gpio.h>
#include <esp_err.h>
#include "bsp_power.h"
#include "drivers/bus/power_i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Common CPU frequency, wake reason, deep sleep, and reset reporting ---- */

bsp_err_t bsp_power_set_cpu_freq_mhz(void *ctx, uint16_t mhz);
uint16_t bsp_power_get_cpu_freq_mhz(void *ctx);
bsp_wake_reason_t bsp_power_get_wake_reason_common(void);
bsp_err_t bsp_power_enter_deep_sleep_gpio(gpio_num_t wake_gpio, bool active_low);
void bsp_power_report_reset_common(void);

/* ---- Downward callback registries (keeps eink_bsp 0-dependency on main/) ---- */

typedef esp_err_t (*bsp_battery_shutdown_cb_t)(bool low_voltage);

void bsp_power_register_battery_shutdown_cb(bsp_battery_shutdown_cb_t cb);
esp_err_t bsp_power_invoke_battery_shutdown_cb(bool low_voltage);

typedef struct {
    bool (*read_voltage_current)(uint16_t *out_mv, int16_t *out_ma, void *ctx);
    bool (*get_cached_level)(int *out_level, bool *out_charging, bool *out_discharging, void *ctx);
    void *ctx;
} bsp_gauge_reader_t;

void bsp_power_register_gauge_reader(const bsp_gauge_reader_t *reader);
bool bsp_power_read_gauge_voltage_current(uint16_t *out_mv, int16_t *out_ma);
bool bsp_power_get_cached_battery_level(int *out_level, bool *out_charging, bool *out_discharging);

/**
 * @brief Transition hooks registered by main/ board glue while display/input/storage
 *        subsystems migrate in Wave 5.3. All fields are optional (NULL = pure-BSP path).
 */
typedef struct {
    bsp_err_t (*set_rail)(bsp_power_rail_t rail, bool on);
    bsp_err_t (*prepare_light_sleep)(void);
    bsp_err_t (*light_sleep_cycle)(uint64_t max_sleep_us, bsp_sleep_cancel_fn_t cancel_cb, void *cancel_ctx);
    bsp_err_t (*resume_from_sleep)(void);
    bsp_err_t (*prepare_power_off)(void);
    bsp_err_t (*power_off)(void);
} bsp_power_board_hooks_t;

void bsp_power_register_board_hooks(const bsp_power_board_hooks_t *hooks);
const bsp_power_board_hooks_t *bsp_power_get_board_hooks(void);

/* ---- Optional hardware charger IC ops (implemented only by boards with a charger IC) ---- */

#define BSP_CHARGER_STAT_NOT     0u
#define BSP_CHARGER_STAT_CC      1u
#define BSP_CHARGER_STAT_CV      2u
#define BSP_CHARGER_STAT_TOPOFF  3u
#define BSP_CHARGER_UV_SHUTDOWN_MV 3100u

typedef struct {
    uint8_t     i2c_addr;
    esp_err_t (*init)(const power_i2c_t *bus);
    bool      (*is_ready)(void);
    void      (*vreg_suspend_for_sleep)(void);
    void      (*vreg_resume_after_sleep)(void);
    esp_err_t (*enable_charge)(bool enable);
    esp_err_t (*is_charge_enabled)(bool *enabled);
    esp_err_t (*enable_otg)(bool enable);
    esp_err_t (*is_otg_enabled)(bool *enabled);
    esp_err_t (*set_ichg_ma)(uint32_t ma);
    esp_err_t (*get_ichg_ma)(uint32_t *ma);
    esp_err_t (*get_vreg_mv)(uint32_t *mv);
    esp_err_t (*get_chrg_stat)(uint8_t *stat);
    esp_err_t (*get_vbus_stat)(uint8_t *stat);
    esp_err_t (*enter_batfet_shutdown)(void);
    const char *(*chrg_stat_str)(uint8_t stat);
    const char *(*vbus_stat_str)(uint8_t stat);
} bsp_charger_ops_t;

/** @brief Active board's charger IC ops, or NULL on boards without a programmable charger IC. */
const bsp_charger_ops_t *bsp_charger_get_ops(void);

/* ---- Optional hardware battery gauge IC ops (implemented only by boards with those ICs) ---- */

typedef struct {
    uint16_t mv;
    int16_t  ma;
    uint16_t soc;
    uint16_t design_mah;
    uint16_t full_mah;
    uint16_t remaining_mah;
    uint16_t status;
    bool     voltage_valid;
    bool     gauging;
    bool     design_mismatch;
    bool     soc_valid;
} bsp_bq27220_sample_t;

typedef struct {
    bool (*read_state)(bool *out_fcc_init, int *out_config_ver, void *ctx);
    bool (*invalidate_version)(void *ctx);
    bool (*save_state)(bool fcc_init, int config_ver, void *ctx);
    void *ctx;
} bsp_bq27220_nvs_hooks_t;

typedef struct {
    bool (*configure)(const power_i2c_t *bus, uint16_t design_mah, const bsp_bq27220_nvs_hooks_t *nvs);
    bool (*read_sample)(const power_i2c_t *bus, uint16_t design_mah, bsp_bq27220_sample_t *out_sample);
} bsp_bq27220_ops_t;

/** @brief Active board's BQ27220 chip-SOC driver ops, or NULL on boards without BQ27220. */
const bsp_bq27220_ops_t *bsp_bq27220_get_ops(void);

typedef struct {
    uint8_t  i2c_addr;
    uint16_t sense_milliohm;
    bool (*can_sample)(uint8_t state);
    bool (*check_active)(const power_i2c_t *bus, uint8_t *out_state);
    bool (*init_chip)(const power_i2c_t *bus, uint8_t *out_state);
    bool (*read_voltage_mv)(const power_i2c_t *bus, int32_t *out_mv);
    bool (*read_current_ma)(const power_i2c_t *bus, int32_t *out_ma);
} bsp_cx2271_ops_t;

/** @brief Active board's CX2271 gauge driver ops, or NULL on boards without CX2271. */
const bsp_cx2271_ops_t *bsp_cx2271_get_ops(void);

typedef struct {
    esp_err_t (*init)(void);
    bsp_charge_state_t (*get_state)(void);
} bsp_adc_charge_ops_t;

/** @brief Active board's ADC+DONE charge status ops, or NULL on boards without it. */
const bsp_adc_charge_ops_t *bsp_adc_charge_get_ops(void);

#ifdef __cplusplus
}
#endif

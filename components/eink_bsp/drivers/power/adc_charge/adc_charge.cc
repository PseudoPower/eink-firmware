#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_check.h>
#include <esp_log.h>
#include "drivers/power/adc_charge/adc_charge.h"

static const char *TAG = "BspAdcCharge";

static adc_oneshot_unit_handle_t s_charge_adc = nullptr;
static adc_channel_t s_charge_channel;
static gpio_num_t s_stat_gpio = GPIO_NUM_NC;
static gpio_num_t s_done_gpio = GPIO_NUM_NC;
static int s_usb_absent_max_mv = 400;

esp_err_t bsp_adc_charge_init(gpio_num_t stat_gpio, gpio_num_t done_gpio, int usb_absent_max_mv) {
    if (s_charge_adc != nullptr) {
        return ESP_OK;
    }
    s_stat_gpio = stat_gpio;
    s_done_gpio = done_gpio;
    s_usb_absent_max_mv = usb_absent_max_mv;

    adc_unit_t unit;
    ESP_RETURN_ON_ERROR(adc_oneshot_io_to_channel(stat_gpio, &unit, &s_charge_channel), TAG,
                        "charge ADC GPIO mapping");
    gpio_config_t done = {};
    done.pin_bit_mask = 1ULL << done_gpio;
    done.mode = GPIO_MODE_INPUT;
    done.pull_up_en = GPIO_PULLUP_ENABLE;  // DONE 开漏，低电平表示充满
    ESP_RETURN_ON_ERROR(gpio_config(&done), TAG, "charge DONE gpio");

    adc_oneshot_unit_init_cfg_t init = {};
    init.unit_id = unit;
    init.clk_src = ADC_RTC_CLK_SRC_DEFAULT;
    adc_oneshot_unit_handle_t adc = nullptr;
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&init, &adc), TAG, "charge ADC unit");

    adc_oneshot_chan_cfg_t channel = {};
    channel.atten = ADC_ATTEN_DB_12;
    channel.bitwidth = ADC_BITWIDTH_DEFAULT;
    const esp_err_t err = adc_oneshot_config_channel(adc, s_charge_channel, &channel);
    if (err != ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(adc_oneshot_del_unit(adc));
        ESP_LOGE(TAG, "operation=charge_status stage=adc_config code=0x%x", static_cast<unsigned>(err));
        return err;
    }
    s_charge_adc = adc;
    return ESP_OK;
}

bsp_charge_state_t bsp_adc_charge_get_state(void) {
    if (s_charge_adc == nullptr || s_done_gpio == GPIO_NUM_NC) {
        return BSP_CHARGE_UNKNOWN;
    }
    if (gpio_get_level(s_done_gpio) == 0) {
        return BSP_CHARGE_FULL;
    }
    int raw = 0;
    static bool read_failed = false;
    const esp_err_t err = adc_oneshot_read(s_charge_adc, s_charge_channel, &raw);
    if (err != ESP_OK && !read_failed) {
        ESP_LOGW(TAG, "operation=charge_status stage=adc_read code=0x%x", static_cast<unsigned>(err));
    }
    read_failed = err != ESP_OK;
    if (read_failed) {
        return BSP_CHARGE_UNKNOWN;
    }
    // 按 12 位 ADC 和 3.3 V 满量程估算电阻网络电压。
    const int mv = raw * 3300 / 4095;
    return mv > s_usb_absent_max_mv ? BSP_CHARGE_CHARGING : BSP_CHARGE_DISCHARGING;
}

static esp_err_t adc_charge_init_default(void) {
    return bsp_adc_charge_init(s_stat_gpio, s_done_gpio, s_usb_absent_max_mv);
}

const bsp_adc_charge_ops_t *bsp_adc_charge_get_driver_ops(gpio_num_t stat_gpio, gpio_num_t done_gpio,
                                                          int usb_absent_max_mv) {
    s_stat_gpio = stat_gpio;
    s_done_gpio = done_gpio;
    s_usb_absent_max_mv = usb_absent_max_mv;
    static const bsp_adc_charge_ops_t s_ops = {
        .init = adc_charge_init_default,
        .get_state = bsp_adc_charge_get_state,
    };
    return &s_ops;
}

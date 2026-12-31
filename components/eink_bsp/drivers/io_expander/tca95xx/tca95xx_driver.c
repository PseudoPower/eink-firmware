#include <stdlib.h>
#include <driver/gpio.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "drivers/bus/peripheral_i2c_bus.h"
#include "drivers/bus/power_i2c.h"
#include "drivers/io_expander/tca95xx/tca95xx_driver.h"

static const char* TAG = "Tca95xx";

typedef struct {
    esp_io_expander_t base;  // 保留 397 现有引脚与电源控制接口
    uint8_t addr;            // 设备地址，句柄由共享总线持有
    uint16_t output;         // 与原 TCA9555 驱动一致的输出锁存缓存
    uint16_t direction;      // 与原 TCA9555 驱动一致的方向缓存
} tca95xx_io_t;

static esp_io_expander_handle_t s_active_handle = NULL;
static StaticSemaphore_t s_input_mutex_storage;
static SemaphoreHandle_t s_input_mutex = NULL;
static portMUX_TYPE s_mutex_init_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_input_cache_value = 0xFFFFu;
static TickType_t s_input_cache_tick = 0;
static TickType_t s_input_fail_tick = 0;
static TickType_t s_input_fail_log_tick = 0;
static bool s_input_failed = false;
static bool s_input_cache_valid = false;

static void ensure_input_mutex(void) {
    if (__atomic_load_n(&s_input_mutex, __ATOMIC_ACQUIRE) != NULL) {
        return;
    }
    portENTER_CRITICAL(&s_mutex_init_mux);
    if (s_input_mutex == NULL) {
        __atomic_store_n(&s_input_mutex, xSemaphoreCreateMutexStatic(&s_input_mutex_storage), __ATOMIC_RELEASE);
    }
    portEXIT_CRITICAL(&s_mutex_init_mux);
}

static esp_err_t expander_read(esp_io_expander_handle_t handle, uint32_t* value) {
    tca95xx_io_t* io = (tca95xx_io_t*)handle;
    uint8_t data[2];
    ESP_RETURN_ON_ERROR(power_i2c_write_read(PeripheralI2cBus_PowerBus(), io->addr, 0, data, sizeof(data), 1000), TAG,
                        "read input failed");
    *value = data[0] | ((uint32_t)data[1] << 8);
    return ESP_OK;
}

static esp_err_t expander_write(esp_io_expander_handle_t handle, uint32_t value, bool direction) {
    tca95xx_io_t* io = (tca95xx_io_t*)handle;
    const uint8_t data[] = {(uint8_t)value, (uint8_t)(value >> 8)};
    ESP_RETURN_ON_ERROR(
        power_i2c_write_reg(PeripheralI2cBus_PowerBus(), io->addr, direction ? 6 : 2, data, sizeof(data), 1000), TAG,
        "write expander register failed");
    if (direction) {
        io->direction = (uint16_t)value;
    } else {
        io->output = (uint16_t)value;
    }
    return ESP_OK;
}

static esp_err_t expander_output(esp_io_expander_handle_t h, uint32_t v) {
    return expander_write(h, v, false);
}

static esp_err_t expander_direction(esp_io_expander_handle_t h, uint32_t v) {
    return expander_write(h, v, true);
}

static esp_err_t expander_get_output(esp_io_expander_handle_t h, uint32_t* v) {
    *v = ((tca95xx_io_t*)h)->output;
    return ESP_OK;
}

static esp_err_t expander_get_direction(esp_io_expander_handle_t h, uint32_t* v) {
    *v = ((tca95xx_io_t*)h)->direction;
    return ESP_OK;
}

static esp_err_t expander_delete(esp_io_expander_handle_t h) {
    if (s_active_handle == h) {
        s_active_handle = NULL;
    }
    free(h);
    return ESP_OK;
}

static esp_err_t expander_reset(esp_io_expander_handle_t h) {
    ESP_RETURN_ON_ERROR(expander_direction(h, 0xffff), TAG, "reset direction failed");
    return expander_output(h, 0xffff);
}

esp_err_t Tca95xx_NewExpander(uint8_t addr, esp_io_expander_handle_t* out) {
    ESP_RETURN_ON_FALSE(out && addr <= 0x7f, ESP_ERR_INVALID_ARG, TAG, "invalid expander arguments");
    *out = NULL;
    tca95xx_io_t* io = calloc(1, sizeof(*io));
    ESP_RETURN_ON_FALSE(io, ESP_ERR_NO_MEM, TAG, "expander transport allocation failed");
    io->addr = addr;
    io->base.config.io_count = 16;
    io->base.config.flags.dir_out_bit_zero = 1;
    io->base.read_input_reg = expander_read;
    io->base.write_output_reg = expander_output;
    io->base.read_output_reg = expander_get_output;
    io->base.write_direction_reg = expander_direction;
    io->base.read_direction_reg = expander_get_direction;
    io->base.del = expander_delete;
    io->base.reset = expander_reset;
    const esp_err_t err = expander_reset(&io->base);
    if (err != ESP_OK) {
        free(io);
        return err;
    }
    *out = &io->base;
    return ESP_OK;
}

void Tca95xx_SetActiveHandle(esp_io_expander_handle_t handle) {
    ensure_input_mutex();
    if (s_input_mutex != NULL) {
        xSemaphoreTake(s_input_mutex, portMAX_DELAY);
    }
    s_active_handle = handle;
    s_input_cache_valid = false;
    s_input_failed = false;
    if (s_input_mutex != NULL) {
        xSemaphoreGive(s_input_mutex);
    }
}

bool Tca95xx_IsReady(void) {
    return s_active_handle != NULL;
}

esp_io_expander_handle_t Tca95xx_GetHandle(void) {
    return s_active_handle;
}

esp_err_t Tca95xx_SetPinLevel(uint8_t io_index, bool high) {
    if (s_active_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (io_index >= 16) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_io_expander_set_level(s_active_handle, 1U << io_index, high ? 1 : 0);
}

esp_err_t Tca95xx_GetPinLevelCached(uint8_t io_index, uint8_t* out_level) {
    if (out_level == NULL || io_index >= 16) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_active_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ensure_input_mutex();
    if (s_input_mutex != NULL) {
        xSemaphoreTake(s_input_mutex, portMAX_DELAY);
    }

    const TickType_t now = xTaskGetTickCount();
    const TickType_t kInputCacheTtlTicks = pdMS_TO_TICKS(20);
    const TickType_t kInputFailBackoffTicks = pdMS_TO_TICKS(200);
    uint32_t value = 0;
    esp_err_t ret = ESP_OK;

    if (s_input_cache_valid && (now - s_input_cache_tick) < kInputCacheTtlTicks) {
        value = s_input_cache_value;
    } else if (s_input_failed && (now - s_input_fail_tick) < kInputFailBackoffTicks) {
        ret = ESP_ERR_TIMEOUT;
    } else {
        uint32_t raw = 0;
        ret = esp_io_expander_get_level(s_active_handle, 0xFFFFu, &raw);
        if (ret == ESP_OK) {
            s_input_cache_value = raw;
            s_input_cache_tick = now;
            s_input_cache_valid = true;
            if (s_input_failed) {
                ESP_LOGI(TAG, "operation=read_input result=recovered");
            }
            s_input_failed = false;
            value = raw;
        } else {
            s_input_fail_tick = now;
            s_input_cache_valid = false;
            const TickType_t since_log = now - s_input_fail_log_tick;
            if (!s_input_failed || since_log >= pdMS_TO_TICKS(5000)) {
                s_input_fail_log_tick = now;
                ESP_LOGW(TAG, "operation=read_input code=%d; cached level not delivered", (int)ret);
            }
            s_input_failed = true;
        }
    }

    if (s_input_mutex != NULL) {
        xSemaphoreGive(s_input_mutex);
    }
    if (ret == ESP_OK) {
        *out_level = (value & (1U << io_index)) ? 1 : 0;
    }
    return ret;
}

esp_err_t Tca95xx_ConfigureIntGpio(gpio_num_t int_gpio) {
    if (int_gpio == GPIO_NUM_NC) {
        return ESP_OK;
    }
    const gpio_config_t int_conf = {
        .pin_bit_mask = 1ULL << int_gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&int_conf);
}

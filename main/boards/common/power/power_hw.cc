#include <esp_log.h>
#include "bsp_power.h"
#include "bsp_profile.h"
#include "power_hw.h"

static PowerHardwareCallbacks s_callbacks{};  // 启动时绑定，后台任务启动后只读

static esp_err_t BspErrToEsp(bsp_err_t err) {
    switch (err) {
        case BSP_OK:                return ESP_OK;
        case BSP_ERR_INVALID_ARG:   return ESP_ERR_INVALID_ARG;
        case BSP_ERR_INVALID_STATE: return ESP_ERR_INVALID_STATE;
        case BSP_ERR_NOT_SUPPORTED: return ESP_ERR_NOT_SUPPORTED;
        case BSP_ERR_NOT_FOUND:     return ESP_ERR_NOT_FOUND;
        case BSP_ERR_NO_MEM:        return ESP_ERR_NO_MEM;
        case BSP_ERR_TIMEOUT:       return ESP_ERR_TIMEOUT;
        case BSP_ERR_ABORTED:       return ESP_ERR_INVALID_STATE;
        default:                    return ESP_FAIL;
    }
}

static bool SleepCancelledCb(void*) {
    return power_hw_sleep_cancelled();
}

void power_hw_configure(const PowerHardwareCallbacks* callbacks) {
    if (callbacks) {
        s_callbacks = *callbacks;
    }
    power_hw_register_topology_hooks();
}

void power_hw_network_prepare_off() {
    if (s_callbacks.prepare_network_power_off) {
        s_callbacks.prepare_network_power_off();
    }
}

void power_hw_network_restored(bool recover) {
    if (s_callbacks.network_power_restored) {
        s_callbacks.network_power_restored(recover);
    }
}

void power_hw_network_resume() {
    if (s_callbacks.resume_network) {
        s_callbacks.resume_network();
    }
}

bool power_hw_sleep_cancelled() {
    return !s_callbacks.sleep_cancelled || s_callbacks.sleep_cancelled();
}

void power_hw_boot_prepare(void) {
    bsp_power_t* pwr = bsp_power_get();
    if (pwr && pwr->ops && pwr->ops->boot_prepare) {
        (void)pwr->ops->boot_prepare(pwr->ctx);
    }
}

esp_err_t power_hw_prepare_power_off(void) {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->prepare_power_off) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return BspErrToEsp(pwr->ops->prepare_power_off(pwr->ctx));
}

esp_err_t power_hw_power_off_pulse(void) {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->power_off) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return BspErrToEsp(pwr->ops->power_off(pwr->ctx));
}

esp_err_t power_hw_standby_rails_park(void) {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->prepare_light_sleep) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return BspErrToEsp(pwr->ops->prepare_light_sleep(pwr->ctx));
}

esp_err_t power_hw_standby_rails_restore(void) {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->resume_from_sleep) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return BspErrToEsp(pwr->ops->resume_from_sleep(pwr->ctx));
}

esp_err_t power_hw_light_sleep_once(uint64_t max_sleep_us) {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->enter_light_sleep) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return BspErrToEsp(pwr->ops->enter_light_sleep(pwr->ctx, max_sleep_us, SleepCancelledCb, nullptr));
}

esp_err_t power_hw_cpu_freq_set(int mhz) {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->set_cpu_freq_mhz) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (mhz <= 0 || mhz > 65535) {
        return ESP_ERR_INVALID_ARG;
    }
    return BspErrToEsp(pwr->ops->set_cpu_freq_mhz(pwr->ctx, static_cast<uint16_t>(mhz)));
}

int power_hw_cpu_freq_get() {
    bsp_power_t* pwr = bsp_power_get();
    if (!pwr || !pwr->ops || !pwr->ops->get_cpu_freq_mhz) {
        return 0;
    }
    return static_cast<int>(pwr->ops->get_cpu_freq_mhz(pwr->ctx));
}

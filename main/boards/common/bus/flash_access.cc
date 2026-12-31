#include <esp_log.h>
#include "bsp_profile.h"
#include "flash_access.h"

static const char* TAG = "FlashAccess";

static std::recursive_mutex& FlashCacheMutex() {
    static std::recursive_mutex mutex;
    return mutex;
}

static esp_err_t BspErrToEsp(bsp_err_t err) {
    switch (err) {
        case BSP_OK:                return ESP_OK;
        case BSP_ERR_INVALID_ARG:   return ESP_ERR_INVALID_ARG;
        case BSP_ERR_INVALID_STATE: return ESP_ERR_INVALID_STATE;
        case BSP_ERR_NOT_SUPPORTED: return ESP_ERR_NOT_SUPPORTED;
        case BSP_ERR_NOT_FOUND:     return ESP_ERR_NOT_FOUND;
        case BSP_ERR_NO_MEM:        return ESP_ERR_NO_MEM;
        case BSP_ERR_TIMEOUT:       return ESP_ERR_TIMEOUT;
        default:                    return ESP_FAIL;
    }
}

FlashCacheGuard::FlashCacheGuard() : lock_(FlashCacheMutex()) {}

FlashAccessGuard::FlashAccessGuard() {
    status_ = BspErrToEsp(bsp_bus_quiesce_for_flash(true));
    if (status_ != ESP_OK) {
        ESP_LOGE(TAG, "bus admission failed: code=%d; Flash operation rejected", static_cast<int>(status_));
    }
}

FlashAccessGuard::~FlashAccessGuard() {
    if (status_ == ESP_OK) {
        (void)bsp_bus_quiesce_for_flash(false);
    }
}

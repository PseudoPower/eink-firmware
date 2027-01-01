#include "boot_slot.h"

#include <driver/gpio.h>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include "boards/common/bus/flash_access.h"
#include "config.h"

static constexpr const char* TAG = "BootSlot";
static constexpr const char* kNamespace = "cartos";
static constexpr const char* kAttempts = "boot_tries";
static constexpr uint8_t kMaxAttempts = 3;
static constexpr uint32_t kHoldMs = 5000;
static constexpr uint32_t kPollMs = 100;

// 引导程序不一定开启自动回滚，因此切换与失败计数都由应用完成。
static esp_err_t SelectOtherSlot() {
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    if (other == nullptr || other == esp_ota_get_running_partition()) {
        return ESP_ERR_NOT_FOUND;  // 单槽分区表，只能从电脑恢复
    }
    FlashAccessGuard guard;
    if (guard.status() != ESP_OK) {
        return guard.status();
    }
    esp_app_desc_t app{};
    const esp_err_t err = esp_ota_get_partition_description(other, &app);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGW(TAG, "switching to %s: %s %s", other->label, app.project_name, app.version);
    return esp_ota_set_boot_partition(other);  // 校验整个镜像，损坏时不切换
}

static uint8_t Attempts() {
    nvs_handle_t nvs;
    uint8_t tries = 0;
    if (nvs_open(kNamespace, NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, kAttempts, &tries);
        nvs_close(nvs);
    }
    return tries;
}

static void SetAttempts(uint8_t tries) {
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, kAttempts, tries);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "attempts not kept: %s", esp_err_to_name(err));
    }
}

static void WatchKey(void*) {
    uint32_t held = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
        if (gpio_get_level(BOOT_BUTTON_GPIO) != 0) {
            held = 0;
            continue;
        }
        held += kPollMs;
        if (held != kHoldMs) {
            continue;
        }
        const esp_err_t err = SelectOtherSlot();
        if (err == ESP_OK) {
            esp_restart();
        }
        ESP_LOGE(TAG, "no other firmware to go back to: %s", esp_err_to_name(err));
    }
}

void BootSlotWatchKey() {
    const gpio_config_t key = {
        .pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key));
    // 优先级高于界面与解码，主任务卡住时仍然有效；写 Flash 须用内部 RAM 栈。
    if (xTaskCreate(WatchKey, "boot_slot", 4096, nullptr, 12, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "the key will not switch back: no memory");
    }
}

void BootSlotBegin() {
    const uint8_t tries = Attempts();
    if (tries >= kMaxAttempts) {
        SetAttempts(0);  // 回来时重新计数
        const esp_err_t err = SelectOtherSlot();
        if (err == ESP_OK) {
            esp_restart();
        }
        ESP_LOGE(TAG, "%u starts without a desktop, and nothing to go back to: %s", unsigned(tries),
                 esp_err_to_name(err));
    }
    SetAttempts(tries >= kMaxAttempts ? 1 : tries + 1);
}

void BootSlotConfirm() {
    SetAttempts(0);
    // 397 的引导程序开启了自动回滚，在这里结束它的等待。
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        FlashAccessGuard guard;
        if (guard.status() == ESP_OK) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ota_mark_app_valid_cancel_rollback());
        }
    }
}

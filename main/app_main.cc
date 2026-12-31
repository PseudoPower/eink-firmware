/**
 * @file app_main.cc
 * @brief 初始化公共运行环境并启动应用
 */
#include <esp_event.h>
#include <esp_log.h>
#include <sdkconfig.h>
#if !CONFIG_METALIO_LINKUI
#include <nvs_flash.h>
#else
#include "boards/common/storage/linkui_storage.h"
#endif
#if CONFIG_EINK_MINIMAL_UI
#include "bsp_power.h"
#include "ui/minimal/minimal_shell_app.h"
#else
#include "infra/network/background_polling.h"
#include "boards/common/power/power_hw.h"
#include "boards/common/storage/sd_access.h"
#include "business/reader/list_thumbnail_cache.h"
#include "infra/network/http/http_download_file.h"
#include "sysmgmt/application.h"
#include "sysmgmt/power/power_lifecycle.h"
#endif

#define TAG "Main"

extern "C" void app_main(void) {
    // SDK 调频配置会随屏幕刷新频繁打印，默认仅保留该模块的告警和错误。
    esp_log_level_set("pm", ESP_LOG_WARN);

#if CONFIG_EINK_MINIMAL_UI
    if (bsp_power_t *pwr = bsp_power_get();
        pwr != nullptr && pwr->ops != nullptr && pwr->ops->boot_prepare != nullptr) {
        (void)pwr->ops->boot_prepare(pwr->ctx);
    }

    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Zero-LVGL Minimal E-Ink Shell bring-up");
    MinimalShellApp_Run();
#else
    SdAccessConfigureCacheRelease(ClearListThumbnailCache);
    PowerLifecycleInit();
    HttpDownloadConfigureActivity([] { BackgroundPolling::GetInstance().Pause(); },
                                  [] { BackgroundPolling::GetInstance().Resume(); });
    power_hw_boot_prepare();

    ESP_ERROR_CHECK(esp_event_loop_create_default());

#if !CONFIG_METALIO_LINKUI
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
#else
    ESP_ERROR_CHECK(LinkuiInitStorage());
#endif

    ESP_LOGI(TAG, "Board bring-up");
    if (!Application::GetInstance().Start()) {
        ESP_LOGW(TAG, "startup incomplete");
    }
#endif

    // 运行期由消息调度与显示任务接管；返回后 SDK 回收启动任务的栈。
}

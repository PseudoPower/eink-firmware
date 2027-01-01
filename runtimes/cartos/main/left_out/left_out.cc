// 旧固件有、本固件没有的部分：无线网络、写到卡上的日志、按键自定义、书籍资料的整理。
// 电源与存储源码仍会调用它们，这里给出“没有”时的结果。
#include "boards/common/storage/sd_log_writer.h"
#include "infra/storage/key_bindings.h"
#include "infra/storage/sd_data_layout.h"
#include "infra/storage/sd_paths.h"
#include "infra/network/wifi_radio.h"

WifiRadio& WifiRadio::GetInstance() {
    static WifiRadio instance;
    return instance;
}

esp_err_t WifiRadio::PauseForSleep(bool) { return ESP_OK; }
esp_err_t WifiRadio::ResumeFromSleep() { return ESP_OK; }

void SdLogWriter_OnSdMounted() {}
void SdLogWriter_OnSdUnmounting() {}

// 卡上的书与阅读记录属于旧固件，不在这里搬动。
void SdDataPrepare() {}
int SdEnsureAppLayout(void) { return 1; }

// 待机时只有电源键有效：短按唤醒，长按关机。
bool KeyBindingsNeedsWake(BindingKey key) { return key == BindingKey::Power; }

BindingAction KeyBindingsStandbyAction(BindingKey key, bool long_press) {
    if (key != BindingKey::Power) {
        return BindingAction::None;
    }
    return long_press ? BindingAction::Shutdown : BindingAction::Wake;
}

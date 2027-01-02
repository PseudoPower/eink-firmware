// 没有无线网络的机型：电源源码仍会调用它们。
#include "infra/network/wifi_radio.h"

WifiRadio& WifiRadio::GetInstance() {
    static WifiRadio instance;
    return instance;
}

esp_err_t WifiRadio::PauseForSleep(bool) { return ESP_OK; }
esp_err_t WifiRadio::ResumeFromSleep() { return ESP_OK; }

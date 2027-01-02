#include "card_lending.h"

#include <esp_log.h>
#include "board.h"
#include "boards/common/storage/SdCardManager.hpp"
#include "sysmgmt/power/policy/power_policy.h"
#include "usb_disk.h"

static constexpr const char* TAG = "CardLending";

bool CardLend() {
    auto& sd = SdCardManager::GetInstance();
    auto& policy = PowerPolicy::GetInstance();
    policy.Acquire(PowerNeed::UsbVirtualDisk);
    sdmmc_card_t* card = sd.InitRawCardForMsc();
    if (card != nullptr && usb_disk_start(card)) {
        BoardRouteUsb(true);
        return true;
    }
    ESP_LOGE(TAG, "not lent: %s", card != nullptr ? "USB" : "card");
    if (!sd.RemountVfsFromCard()) {
        ESP_LOGE(TAG, "card not mounted again");
    }
    policy.Release(PowerNeed::UsbVirtualDisk);
    return false;
}

void CardTakeBack() {
    usb_disk_stop();
    BoardRouteUsb(false);
}

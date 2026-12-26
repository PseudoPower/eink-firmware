#include "ble_page_turner.h"
#include <cstring>

// Keep the on-disk format readable even on builds without the NimBLE host.
// Types 0..3 represent public, random, public identity and random identity.
static constexpr uint8_t kLastAddressType = 3;

bool BlePageTurnerProfilesValid(const uint8_t* bytes, size_t length) {
    if (!bytes || !length || bytes[0] < 1 || bytes[0] > 5) {
        return false;
    }
    const bool legacy = bytes[0] < 5;
    const size_t stride = bytes[0] == 3 ? 9 : 10;
    const size_t offset = legacy ? 2 : 1;
    if (length < offset || (length - offset) % stride) {
        return false;
    }
    size_t count = (length - offset) / stride;
    if (legacy) {
        constexpr size_t kLegacySlots = 3;  // 旧格式固定槽位，仅用于迁移
        if (count != kLegacySlots || bytes[1] > kLegacySlots) {
            return false;
        }
        count = bytes[1];
    }
    if (count > kBlePageTurnerMaxDevices) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const auto* record = bytes + offset + i * stride;
        if (record[0] > kLastAddressType || (record[7] && record[7] == record[8]) ||
            (bytes[0] >= 4 && record[9] >= static_cast<uint8_t>(BlePageTurnerModel::kCount)) ||
            (!legacy && (record[7] > 2 || record[8] > 2))) {
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto* previous = bytes + offset + j * stride;
            if (record[0] == previous[0] && !std::memcmp(record + 1, previous + 1, 6)) {
                return false;
            }
        }
    }
    return true;
}

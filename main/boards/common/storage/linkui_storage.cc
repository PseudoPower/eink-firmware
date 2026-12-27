#include "boards/common/storage/linkui_storage.h"

#include <cstring>
#include <esp_blockdev.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <nvs_flash.h>

namespace {
constexpr size_t kSize = 64 * 1024;
constexpr size_t kPage = 4096;
esp_blockdev_t disk{};
uint8_t* memory;

bool Fits(uint64_t address, size_t length) {
    return address <= kSize && length <= kSize - address;
}

esp_err_t Read(esp_blockdev_handle_t, uint8_t* dest, size_t capacity, uint64_t address, size_t length) {
    if (!dest || capacity < length || !Fits(address, length)) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(dest, memory + address, length);
    return ESP_OK;
}

esp_err_t Write(esp_blockdev_handle_t, const uint8_t* src, uint64_t address, size_t length) {
    if (!src || !Fits(address, length)) {
        return ESP_ERR_INVALID_ARG;
    }
    // Match the AND-write semantics that NVS expects from erased flash.
    for (size_t i = 0; i < length; ++i) {
        memory[address + i] &= src[i];
    }
    return ESP_OK;
}

esp_err_t Erase(esp_blockdev_handle_t, uint64_t address, size_t length) {
    if (!Fits(address, length) || address % kPage || length % kPage) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(memory + address, 0xff, length);
    return ESP_OK;
}

esp_err_t Control(esp_blockdev_handle_t dev, uint8_t command, void* args) {
    if (command != ESP_BLOCKDEV_CMD_ERASE_CONTENTS && command != ESP_BLOCKDEV_CMD_MARK_DELETED) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!args) {
        return ESP_ERR_INVALID_ARG;
    }
    auto* range = static_cast<esp_blockdev_cmd_arg_erase_t*>(args);
    return Erase(dev, range->start_addr, range->erase_len);
}

esp_err_t Noop(esp_blockdev_handle_t) { return ESP_OK; }
const esp_blockdev_ops_t ops = {
    .read = Read, .write = Write, .erase = Erase, .sync = Noop, .ioctl = Control, .release = Noop,
};

bool Matches(const char* label, esp_partition_type_t type, esp_partition_subtype_t sub, size_t start, size_t size) {
    auto* p = esp_partition_find_first(type, sub, label);
    return p && p->address == start && p->size == size && !p->encrypted;
}
}  // namespace

esp_err_t LinkuiInitStorage() {
    if (memory ||
        !Matches("nvs", ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, 0x9000, 0x6000) ||
        !Matches("otadata", ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, 0xf000, 0x2000) ||
        !Matches("ota_0", ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, 0x20000, 0x500000) ||
        !Matches("assets", ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, 0x520000, 0x700000) ||
        !Matches("storage", ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, 0xc20000, 0x3e0000)) {
        return ESP_ERR_INVALID_STATE;
    }
    memory = static_cast<uint8_t*>(heap_caps_malloc(kSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!memory) {
        return ESP_ERR_NO_MEM;
    }
    memset(memory, 0xff, kSize);
    disk.ops = &ops;
    ESP_BLOCKDEV_FLAGS_INST_CONFIG_DEFAULT(disk.device_flags);
    disk.geometry.disk_size = kSize;
    disk.geometry.read_size = disk.geometry.write_size = 1;
    disk.geometry.recommended_read_size = disk.geometry.recommended_write_size = 32;
    disk.geometry.erase_size = disk.geometry.recommended_erase_size = kPage;
    return nvs_flash_init_partition_bdl("nvs", &disk);
}

// Last line of defense for SDK and third-party callers. Never call through.
extern "C" {
esp_err_t __wrap_esp_flash_write(esp_flash_t*, const void*, uint32_t, uint32_t) {
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t __wrap_esp_flash_write_encrypted(esp_flash_t*, uint32_t, const void*, uint32_t) {
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t __wrap_esp_flash_erase_region(esp_flash_t*, uint32_t, uint32_t) {
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t __wrap_esp_flash_erase_chip(esp_flash_t*) {
    return ESP_ERR_NOT_SUPPORTED;
}
}

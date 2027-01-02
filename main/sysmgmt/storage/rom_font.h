#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <esp_partition.h>

/** @brief 指向单槽 user_font 分区的虚拟字体文件名，兼容 NVS 偏好与 BookReaderPrefs。 */
inline constexpr const char* kRomFontFile = "@rom.ttf";

struct RomFontInfo {
    bool supported = false;
    bool installed = false;
    uint32_t size_bytes = 0;
    uint32_t capacity_bytes = 0;
    uint32_t generation = 0;
    std::string filename;
    std::string display_name;
};

enum class RomFontStatus {
    kOk = 0,
    kUnsupported,
    kInvalidFile,
    kTooLarge,
    kInUse,
    kIoError,
    kFlashError,
    kVerifyFailed,
    kCancelled,
    kNoMemory,
};

struct RomFontMapping {
    const uint8_t* data = nullptr;
    size_t size = 0;
    uint32_t generation = 0;
    esp_partition_mmap_handle_t handle = 0;

    ~RomFontMapping();
    RomFontMapping(const RomFontMapping&) = delete;
    RomFontMapping& operator=(const RomFontMapping&) = delete;
    RomFontMapping() = default;
};

/** @brief 判断文件名是否为 ROM 虚拟字体标识。 */
bool RomFontIsFile(const char* filename);

/** @brief 判断完整或相对路径是否指向 ROM 虚拟字体。 */
bool RomFontIsPath(const char* path);

/** @brief 当前固件分区表是否提供可写 user_font 分区。 */
bool RomFontSupported();

/** @brief 读取 ROM 字体分区状态与元信息（带内存缓存，不频繁访问 Flash）。 */
RomFontInfo RomFontQuery();

/** @brief 在内部 DRAM 栈上提前完成 user_font 的零拷贝 XIP 映射，供任意任务（含 PSRAM 栈任务）安全复用。 */
bool RomFontEnsureMapped();

/** @brief 获取已安装 ROM 字体的零拷贝 XIP mmap 映射；无有效字体或正在烧录时返回空。 */
std::shared_ptr<const RomFontMapping> RomFontAcquire();

/** @brief 释放常驻 mmap 缓存句柄（不强制中断外部仍持有的映射），供烧录/清除前调用。 */
void RomFontReleaseCache();

/** @brief 将 SD 卡上的 .ttf/.otf 字体流式烧录到 user_font 分区并做整包 CRC32 回读校验。
 *  @note 须在内部 DRAM 栈任务（如 TaskDomain::Storage）上调用，且调用前应先卸载正在使用 @rom.ttf 的字体实例。
 */
RomFontStatus RomFontInstallFromFile(const char* sd_path, const char* filename,
                                     const std::function<void(int pct, const char* stage)>& on_progress = {},
                                     const std::atomic<bool>* cancel = nullptr);

/** @brief 擦除 user_font 头部扇区以清除已烧录 ROM 字体；须在内部 DRAM 栈任务上调用。 */
RomFontStatus RomFontClear();

/** @brief 将错误码转为简短中文提示。 */
const char* RomFontStatusText(RomFontStatus status);

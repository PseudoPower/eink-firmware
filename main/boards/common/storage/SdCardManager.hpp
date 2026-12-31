#pragma once

#include <cstdint>
#include <atomic>
#include <memory>
#include <driver/sdmmc_host.h>
#include <esp_err.h>
#include <sdmmc_cmd.h>
#include "infra/storage/sd_paths.h"
#include "infra/storage/storage_error.h"

struct SdCapacityResult {
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    unsigned mount_generation = 0;  // 查询对应的介质代次
    bool ok = false;
    StorageError error;
    std::atomic<bool> ready{false};  // 发布后读取容量与结果
};

/**
 * @brief SDMMC 单例：在 main/ 维护 SdAccessTransaction 事务仲裁、目录布局与日志协作，
 *        物理挂载/卸载/停放/恢复与裸卡句柄委派给 eink_bsp (bsp_storage_get())。
 */
class SdCardManager {
public:
    static constexpr const char* kMountPoint = SD_MOUNT_POINT;

    /** @brief 获取 SD 挂载与裸卡生命周期的常驻管理器 */
    static SdCardManager& GetInstance();

    SdCardManager(const SdCardManager&) = delete;
    SdCardManager& operator=(const SdCardManager&) = delete;

    /** @brief 配置 1-bit 模式 DAT3/CD 上拉（若当前板卡需要）并解除休眠引脚保持 */
    void PrepareBootPins();

    /** @brief 挂载 FAT 到 SD_MOUNT_POINT（可重复调用） */
    bool Mount();

    /** @brief 卸载 VFS；若持有 raw card 一并释放 */
    bool Unmount();

    /** @brief 浅睡前在 SdAccessTransition + 零句柄条件下停放 SD 与引脚（幂等） */
    bool ParkForSleep();

    /** @brief 浅睡唤醒后解除引脚保持并按板级策略恢复挂载 */
    bool RestoreFromSleep();

    /**
     * @brief 卸 VFS 后重新 sdmmc_card_init，供 TinyUSB MSC 使用
     * @return raw card，失败为 nullptr
     */
    sdmmc_card_t* InitRawCardForMsc();

    /** @brief 释放 InitRawCardForMsc 持有的 card */
    void ReleaseRawCard();

    /** @brief MSC 把卡交回本机 APP 挂载时同步标志 */
    void NotifyExternalAppMount(sdmmc_card_t* card);

    /** @brief 卡已导出给 USB 主机（本机 VFS 不可用） */
    void NotifyExportedToHost();

    /** @brief USB 停用后尽量恢复本机 VFS */
    bool RemountVfsFromCard();

    /** @brief 查询挂载状态快照，实际文件访问仍须经过统一访问许可 */
    bool IsMounted() const;

    /** @brief 查询是否持有卡对象的状态快照 */
    bool HasCard() const;

    /** @brief 提交当前介质容量查询；工作任务持有结果，未接纳时返回空。 */
    std::shared_ptr<const SdCapacityResult> QueryCapacityAsync();

    /** @brief 本次启动是否发生过 SD 数据读写错误 */
    bool HasIoError() const;

private:
    SdCardManager() = default;
    bool FinalizeMountedCard(sdmmc_card_t* mounted_card);

    std::atomic<sdmmc_card_t*> card_{nullptr};
    std::atomic<bool> mounted_{false};
    bool raw_owned_ = false;
};

#pragma once

#include <atomic>
#include <mutex>

class BackgroundPollGuard;

/**
 * @brief 后台轮询与前台传输/升级任务之间的暂停仲裁器。
 */
class BackgroundPolling {
public:
    static BackgroundPolling& GetInstance();

    /** @brief 增加暂停占用，阻止新的后台轮询启动。 */
    void Pause();

    /** @brief 归还一次暂停占用，最后一次归还时标记需要重新检查。 */
    void Resume();

    /** @brief 查询当前是否存在暂停占用。 */
    bool IsPaused() const;

    /** @brief 查询后台轮询任务是否仍在运行。 */
    bool IsBusy();

    /** @brief 请求在可运行时执行一次检查。 */
    void RequestCheck();

    /** @brief 查询是否有尚未交付的检查请求。 */
    bool HasCheckRequest() const;

    /** @brief 取走并清除已合并的检查请求。 */
    bool TakeCheckRequest();

private:
    friend class BackgroundPollGuard;
    BackgroundPolling() = default;
    bool TryBegin();
    void Finish();

    std::mutex mutex_;
    unsigned pause_count_ = 0;
    bool busy_ = false;
    std::atomic<bool> paused_{false};
    std::atomic<bool> check_requested_{false};
};

class BackgroundPollGuard {
public:
    BackgroundPollGuard();
    ~BackgroundPollGuard();
    BackgroundPollGuard(const BackgroundPollGuard&) = delete;
    BackgroundPollGuard& operator=(const BackgroundPollGuard&) = delete;

    explicit operator bool() const {
        return acquired_;
    }

private:
    bool acquired_;
};

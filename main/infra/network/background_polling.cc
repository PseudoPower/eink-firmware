#include "infra/network/background_polling.h"

BackgroundPolling& BackgroundPolling::GetInstance() {
    static BackgroundPolling instance;
    return instance;
}

void BackgroundPolling::Pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++pause_count_;
    paused_.store(true, std::memory_order_release);
}

void BackgroundPolling::Resume() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pause_count_ == 0) {
        return;
    }
    --pause_count_;
    paused_.store(pause_count_ != 0, std::memory_order_release);
    if (pause_count_ == 0) {
        RequestCheck();
    }
}

bool BackgroundPolling::IsPaused() const {
    return paused_.load(std::memory_order_acquire);
}

bool BackgroundPolling::IsBusy() {
    std::lock_guard<std::mutex> lock(mutex_);
    return busy_;
}

void BackgroundPolling::RequestCheck() {
    check_requested_.store(true, std::memory_order_release);
}

bool BackgroundPolling::TakeCheckRequest() {
    return check_requested_.exchange(false, std::memory_order_acq_rel);
}

bool BackgroundPolling::HasCheckRequest() const {
    return check_requested_.load(std::memory_order_acquire);
}

bool BackgroundPolling::TryBegin() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pause_count_ != 0 || busy_) {
        return false;
    }
    busy_ = true;
    return true;
}

void BackgroundPolling::Finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    busy_ = false;
}

BackgroundPollGuard::BackgroundPollGuard() : acquired_(BackgroundPolling::GetInstance().TryBegin()) {}

BackgroundPollGuard::~BackgroundPollGuard() {
    if (acquired_) {
        BackgroundPolling::GetInstance().Finish();
    }
}

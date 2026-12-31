#include <algorithm>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "bsp_profile.h"
#include "battery_gauge.h"
#include "drivers/power/bsp_power_common.h"
#include "infra/storage/settings.h"
#include "infra/tasks/task_create.h"

#define TAG "BatteryGauge"

static constexpr uint8_t kRegVoltage = 0x08;
static constexpr uint8_t kRegCurrent = 0x0C;
static constexpr int kI2cTimeoutMs = 200;  // 含时钟拉伸
static constexpr int kProbeTimeoutMs = 100;
#if !BOARD_BATTERY_LINEAR
static constexpr uint16_t kDischargeMv[] = BOARD_BATTERY_DISCHARGE_MV;
#endif

static bool BspReaderReadVoltageCurrent(uint16_t* out_mv, int16_t* out_ma, void* ctx) {
    auto* gauge = static_cast<BatteryGauge*>(ctx);
    uint16_t mv = 0;
    int16_t ma = 0;
    if (!gauge->ReadVoltageAndCurrent(mv, ma)) {
        return false;
    }
    *out_mv = mv;
    *out_ma = ma;
    return true;
}

static bool BspReaderGetCachedLevel(int* out_level, bool* out_charging, bool* out_discharging, void* ctx) {
    auto* gauge = static_cast<BatteryGauge*>(ctx);
    int level = 0;
    bool charging = false;
    bool discharging = false;
    if (!gauge->GetCachedBatteryLevel(level, charging, discharging)) {
        return false;
    }
    *out_level = level;
    *out_charging = charging;
    *out_discharging = discharging;
    return true;
}

void BatteryGauge::RegisterBspReader() {
    const bsp_gauge_reader_t reader = {
        .read_voltage_current = BspReaderReadVoltageCurrent,
        .get_cached_level = BspReaderGetCachedLevel,
        .ctx = this,
    };
    bsp_power_register_gauge_reader(&reader);
}

float BatteryGauge::VoltageToPercent(uint16_t mv, bool charging) {
    if (mv <= kBatteryEmptyMv) {
        return 0.0f;
    }
    if (charging || BOARD_BATTERY_LINEAR) {
        if (mv >= kFullConfirmMv) {
            return 100.0f;
        }
        return (mv - kBatteryEmptyMv) * 100.0f / (kFullConfirmMv - kBatteryEmptyMv);
    }
#if !BOARD_BATTERY_LINEAR
    for (int i = 1; i < 11; ++i) {
        if (mv <= kDischargeMv[i]) {
            return (i - 1) * 10.0f + (mv - kDischargeMv[i - 1]) * 10.0f / (kDischargeMv[i] - kDischargeMv[i - 1]);
        }
    }
#endif
    return 100.0f;
}

void BatteryGauge::Begin(const power_i2c_t* bus) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!bus || !bus->device) {
        ESP_LOGE(TAG, "operation=init stage=bus result=invalid");
        return;
    }
    bus_ = *bus;
    RegisterBspReader();
    EnsureReady();
}

void BatteryGauge::SetExternalVoltagePoller(ExternalVoltagePollerFn poller) {
    std::lock_guard<std::mutex> lock(mutex_);
    external_poller_ = poller;
    RegisterBspReader();
}

bool BatteryGauge::ConfigureBq27220() {
    const bsp_bq27220_ops_t* bq = bsp_bq27220_get_ops();
    const bsp_board_profile_t* profile = bsp_board_get_profile();
    if (bq == nullptr || bq->configure == nullptr || profile == nullptr || profile->hints.battery_design_mah == 0) {
        return false;
    }
    Settings settings("bq27220", true);
    const bsp_bq27220_nvs_hooks_t nvs = {
        .read_state = [](bool* out_fcc_init, int* out_config_ver, void* ctx) -> bool {
            auto* s = static_cast<Settings*>(ctx);
            *out_fcc_init = s->GetBool("fcc_init");
            *out_config_ver = s->GetInt("config_ver");
            return !s->ReadFailed();
        },
        .invalidate_version = [](void* ctx) -> bool {
            auto* s = static_cast<Settings*>(ctx);
            return s->EraseKey("config_ver") && s->Commit();
        },
        .save_state = [](bool fcc_init, int config_ver, void* ctx) -> bool {
            auto* s = static_cast<Settings*>(ctx);
            const bool already_init = s->GetBool("fcc_init");
            return ((!already_init && fcc_init ? s->SetBool("fcc_init", true) : true) &&
                    s->SetInt("config_ver", config_ver) && s->Commit());
        },
        .ctx = &settings,
    };
    return bq->configure(&bus_, profile->hints.battery_design_mah, &nvs);
}

bool BatteryGauge::SampleBq27220() {
    const bsp_bq27220_ops_t* bq = bsp_bq27220_get_ops();
    const bsp_board_profile_t* profile = bsp_board_get_profile();
    if (bq == nullptr || bq->read_sample == nullptr || profile == nullptr) {
        return false;
    }
    const int64_t now = esp_timer_get_time();
    if (last_sample_us_ && now - last_sample_us_ < kSamplePeriodUs) {
        return battery_snapshot_.load() != 0;
    }
    last_sample_us_ = now;
    sample_ = {true};
    bsp_bq27220_sample_t hw{};
    if (!bq->read_sample(&bus_, profile->hints.battery_design_mah, &hw)) {
        if (++consecutive_err_ >= 5) {
            ready_ = false;
            battery_snapshot_.store(0, std::memory_order_release);
        }
        return ReportError("read", ESP_FAIL, kRegVoltage);
    }
    consecutive_err_ = 0;
    sample_.mv = hw.mv;
    sample_.ma = hw.ma;
    if (hw.design_mismatch) {
        ready_ = false;
        return ReportError("design_capacity", hw.design_mah, 0x3C);
    }
    if (!hw.soc_valid) {
        return ReportError("soc_invalid", hw.status, 0x3A);
    }
    sample_.percent = hw.soc;
    sample_.design_mah = hw.design_mah;
    sample_.full_mah = hw.full_mah;
    sample_.remaining_mah = hw.remaining_mah;
    if (displayed_soc_ < 0 || static_cast<int>(hw.soc) > displayed_soc_) {
        displayed_soc_ = hw.soc;
        last_soc_step_us_ = now;
    } else if (static_cast<int>(hw.soc) < displayed_soc_ && now - last_soc_step_us_ >= kSocStepUs) {
        --displayed_soc_;
        last_soc_step_us_ = now;
    }
    PublishLevel(displayed_soc_, sample_.ma > 5 && displayed_soc_ < 100, sample_.ma < -5);
    return true;
}

bool BatteryGauge::EnsureReady() {
    const bsp_cx2271_ops_t* cx = bsp_cx2271_get_ops();
    if (cx != nullptr && ready_ && addr_ == cx->i2c_addr) {
        uint8_t state = 0;
        if (!cx->check_active(&bus_, &state)) {
            return false;
        }
        if (!cx->can_sample(state)) {
            ready_ = false;
        }
    }
    if (ready_) {
        return true;
    }
    if (!bus_.device || initializing_ || esp_timer_get_time() < retry_at_us_) {
        return false;
    }
    // 先登记在途任务再检查暂停，避免待机检查与任务创建交错时漏等。
    initializing_ = true;
    if (initialization_paused_) {
        initializing_ = false;
        return false;
    }
    battery_snapshot_.store(0);
    const auto worker = [](void* arg) {
        auto& gauge = *static_cast<BatteryGauge*>(arg);
        {
            std::lock_guard<std::mutex> lock(gauge.mutex_);
            if (!gauge.InitializeGauge()) {
                gauge.retry_at_us_ = esp_timer_get_time() + kRetryDelayUs;
            }
            gauge.initializing_ = false;
        }
        vTaskDelete(nullptr);
    };
    if (FirmwareCreateTask(worker, "gauge_init", 4096, this, 2, nullptr, tskNO_AFFINITY, 0) != pdPASS) {
        retry_at_us_ = esp_timer_get_time() + kRetryDelayUs;
        initializing_ = false;
    }
    return false;
}

bool BatteryGauge::InitializeGauge() {
    model_name_.store(nullptr);
    sample_ = {};
    const bsp_cx2271_ops_t* cx = bsp_cx2271_get_ops();
    int cached = -1;
    bool cache_model = false;
    if (cx != nullptr) {
        Settings settings("battery", true);
        cached = settings.GetInt("gauge", -1);
        cache_model = !settings.ReadFailed();
        if (cached == -1 && cache_model) {
            // SD 卡手动请求和恢复出厂共用此路径，旧标记不能跳过配置。
            Settings bq_nvs("bq27220", true);
            cache_model = bq_nvs.EraseKey("config_ver") && bq_nvs.EraseKey("fcc_init") && bq_nvs.Commit();
            if (!cache_model) {
                ESP_LOGW(TAG, "operation=reset_config result=failed model=pending");
            }
        }
        addr_ = cached == 1 ? cx->i2c_addr : 0x55;
    } else {
        addr_ = 0x55;
    }
    esp_err_t err = power_i2c_probe(&bus_, addr_, kProbeTimeoutMs);
    if (cx != nullptr && err == ESP_ERR_NOT_FOUND) {
        addr_ = addr_ == 0x55 ? cx->i2c_addr : 0x55;
        err = power_i2c_probe(&bus_, addr_, kProbeTimeoutMs);
    }
    if (err != ESP_OK) {
        return ReportError("probe", err);
    }
    if (addr_ == 0x55) {
        model_name_.store("BQ27220", std::memory_order_relaxed);
    }
    const bool is_cx2271 = cx != nullptr && addr_ == cx->i2c_addr;
    uint8_t cx_state = 0;
    if (is_cx2271) {
        if (!cx->init_chip(&bus_, &cx_state)) {
            return ReportError("cx2271_init", cx_state, 0x09);
        }
        model_name_.store("CX2271", std::memory_order_relaxed);
    }

    // 状态就绪与首次采样共用两次检查，第二次等待 500ms。
    int32_t mv = 0;
    for (int i = 0; i < 2; ++i) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        if (is_cx2271 && (cx_state == 0x02 || i > 0)) {
            if (!cx->check_active(&bus_, &cx_state)) {
                return false;
            }
            if (!cx->can_sample(cx_state)) {
                if (i == 1) {
                    return ReportError("activate", cx_state, 0x09);
                }
                continue;
            }
        }
        if (ReadSample(true, mv)) {
            break;
        }
    }
    if (!mv) {
        return false;
    }
#if BOARD_BATTERY_USE_CHIP_SOC
    if (bsp_bq27220_get_ops() != nullptr) {
        // 欠压时让保护任务尽快读取电压和电流，充电恢复后再配置。
        deferred_config_ = addr_ == 0x55 && mv <= static_cast<int32_t>(BSP_CHARGER_UV_SHUTDOWN_MV);
        if (addr_ == 0x55 && !deferred_config_) {
            sample_.chip_soc = ConfigureBq27220();
            if (!sample_.chip_soc) {
                mv = 0;
                ESP_LOGW(TAG, "operation=soc_config result=failed fallback=voltage");
            }
        }
    }
#endif
    ResetDisplay();
    full_confirmed_ = false;
    next_error_us_ = 0;
    ready_ = true;
    SampleLevel(mv);
    if (!ready_) {
        return false;
    }
    if (cx != nullptr) {
        const int model = is_cx2271 ? 1 : 0;
        if (cache_model && cached != model && (is_cx2271 || !BOARD_BATTERY_USE_CHIP_SOC || sample_.chip_soc)) {
            Settings settings("battery", true);
            if (!settings.SetInt("gauge", model) || !settings.Commit()) {
                ESP_LOGW(TAG, "operation=cache_model result=failed");
            }
        }
    }
    ESP_LOGI(TAG, "online addr=0x%02x voltage=%u mV", addr_, static_cast<unsigned>(mv ? mv : sample_.mv));
    return true;
}

bool BatteryGauge::ReadSample(bool voltage, int32_t& sample) {
    const bsp_cx2271_ops_t* cx = bsp_cx2271_get_ops();
    int32_t value = 0;
    uint8_t reg = voltage ? kRegVoltage : kRegCurrent;
    if (cx != nullptr && addr_ == cx->i2c_addr) {
        reg = voltage ? 0x02 : 0x0e;
        const bool ok = voltage ? cx->read_voltage_mv(&bus_, &value) : cx->read_current_ma(&bus_, &value);
        if (!ok) {
            if (++consecutive_err_ >= 5) {
                ready_ = false;
                battery_snapshot_.store(0, std::memory_order_release);
            }
            return ReportError("read", ESP_FAIL, reg);
        }
        consecutive_err_ = 0;
    } else {
        uint16_t raw = 0;
        if (!ReadU16(reg, &raw)) {
            return false;
        }
        value = voltage ? raw : static_cast<int16_t>(raw);
    }
    if (voltage && (value < 2500 || value > 5000)) {
        ready_ = false;
        battery_snapshot_.store(0, std::memory_order_release);
        return ReportError("voltage", value, reg);
    }
    if (!voltage && (value < INT16_MIN || value > INT16_MAX)) {
        return ReportError("current_range", value, reg);
    }
    sample = value;
    return true;
}

bool BatteryGauge::ReadVoltageAndCurrent(uint16_t& mv, int16_t& ma) {
    if (!bsp_has_cap(BSP_CAP_BATTERY_GAUGE)) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sample_.mv == 0) {
            return false;
        }
        mv = sample_.mv;
        ma = sample_.ma;
        return true;
    }
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    return lock && EnsureReady() && ReadVoltageAndCurrentLocked(mv, ma);
}

bool BatteryGauge::ReadVoltageAndCurrentLocked(uint16_t& mv, int16_t& ma, int32_t voltage) {
    int32_t current = 0;
    if ((!voltage && !ReadSample(true, voltage)) || !ReadSample(false, current)) {
        return false;
    }
    mv = static_cast<uint16_t>(voltage);
    ma = static_cast<int16_t>(current);
    return true;
}

void BatteryGauge::PublishLevel(int level, bool charging, bool discharging) {
    battery_snapshot_.store(
        0x100u | static_cast<uint32_t>(level) | (charging ? 0x200u : 0) | (discharging ? 0x400u : 0),
        std::memory_order_release);
}

bool BatteryGauge::GetBatteryLevel(int& level, bool& charging, bool& discharging, Sample* sample) {
    bool valid = false;
    bool have_sample = false;
    if (!bsp_has_cap(BSP_CAP_BATTERY_GAUGE)) {
        std::lock_guard<std::mutex> lock(mutex_);
        valid = SampleLevel();
        have_sample = true;
        if (!valid) {
            battery_snapshot_.store(0, std::memory_order_release);
        }
        if (sample) {
            *sample = sample_;
        }
    } else {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock) {
            if (sample) {
                *sample = {};
            }
            return false;
        }
        valid = EnsureReady() && SampleLevel();
        have_sample = ready_;
        if (!valid) {
            battery_snapshot_.store(0, std::memory_order_release);
        }
        if (sample) {
            *sample = have_sample ? sample_ : Sample{};
        }
    }
    return GetCachedBatteryLevel(level, charging, discharging);
}

bool BatteryGauge::SampleLevel(int32_t initial_mv) {
#if BOARD_BATTERY_USE_CHIP_SOC
    if (sample_.chip_soc) {
        return SampleBq27220();
    }
#endif
    bool full_signal = false;
    bool exit_full = false;
    bool charging = false;
    int charge_dir = 0;

    if (!bsp_has_cap(BSP_CAP_BATTERY_GAUGE)) {
        (void)initial_mv;
        if (external_poller_ != nullptr) {
            voltage_valid_until_us_ = external_poller_(sample_.percent, sample_.mv);
        }
        const bsp_adc_charge_ops_t* adc_charge = bsp_adc_charge_get_ops();
        sample_.charge = (adc_charge != nullptr && adc_charge->get_state != nullptr)
                             ? adc_charge->get_state()
                             : BSP_CHARGE_UNKNOWN;
        if (!sample_.mv || sample_.charge == BSP_CHARGE_UNKNOWN) {
            full_above_since_us_ = 0;
            return false;
        }
        full_signal = sample_.charge == BSP_CHARGE_FULL;
        exit_full = !full_signal;
        charge_dir = sample_.charge == BSP_CHARGE_DISCHARGING ? -1 : 1;
        charging = sample_.charge == BSP_CHARGE_CHARGING;
    } else {
        sample_.mv = 0;
        if (!ReadVoltageAndCurrentLocked(sample_.mv, sample_.ma, initial_mv)) {
            full_above_since_us_ = 0;
            return false;
        }
#if BOARD_BATTERY_USE_CHIP_SOC
        if (deferred_config_ && sample_.mv > kBatteryEmptyMv) {
            ready_ = false;
            return false;
        }
#endif
        const bsp_board_profile_t* profile = bsp_board_get_profile();
        const uint16_t full_exit_mv = profile != nullptr && profile->hints.battery_full_exit_mv > 0
                                          ? profile->hints.battery_full_exit_mv
                                          : static_cast<uint16_t>(kFullConfirmMv - 20);
        full_signal = sample_.mv >= kFullConfirmMv;
        exit_full = sample_.mv < full_exit_mv;
        charging = sample_.ma > 5;
        charge_dir = charging ? 1 : (sample_.ma < -5 ? -1 : 0);
    }

    const int64_t now = esp_timer_get_time();
    if (now < sample_ready_at_us_) {
        return false;
    }
    if (last_sample_us_ != 0 && now - last_sample_us_ > 2 * kSamplePeriodUs) {
        full_above_since_us_ = 0;
    }
    last_sample_us_ = now;
    // 切换充放电方向时重新计时，切换曲线时清空旧滤波值。
    if (charge_dir != last_charge_dir_) {
        if ((charge_dir > 0) != (last_charge_dir_ > 0)) {
            filter_primed_ = false;
        }
        last_charge_dir_ = charge_dir;
        last_soc_step_us_ = now;
    }
    float smoothed;
    if (!filter_primed_ || now - last_filter_us_ >= kSamplePeriodUs) {
        // 无电流测量的板卡（sample_.ma==0）始终按放电曲线换算。
        smoothed = FilterPush(VoltageToPercent(sample_.mv, sample_.ma > 5));
        last_filter_us_ = now;
    } else {
        smoothed = filter_sum_ / kFilterSize;
    }

    if (!full_signal) {
        full_above_since_us_ = 0;
    } else if (!full_above_since_us_) {
        full_above_since_us_ = now;
    } else if (now - full_above_since_us_ >= kFullHoldUs) {
        full_confirmed_ = true;
    }
    if (exit_full) {
        full_confirmed_ = false;
    }

    // 未确认满电时保留最后一档，尾充结束后仍允许步进到 100%。
    const int stepped = static_cast<int>(smoothed) / kSocStepPct * kSocStepPct;
    const int target = full_confirmed_ ? 100 : std::clamp(stepped, 0, 100 - kSocStepPct);
    if (displayed_soc_ < 0) {
        displayed_soc_ = target;
        last_soc_step_us_ = now;
    } else if (now - last_soc_step_us_ >= kSocStepUs) {
        const bool increasing = charge_dir > 0 || full_confirmed_;
        if (increasing ? target > displayed_soc_ : target < displayed_soc_) {
            displayed_soc_ += increasing ? kSocStepPct : -kSocStepPct;
            last_soc_step_us_ = now;
        }
    }
    PublishLevel(displayed_soc_, charging && displayed_soc_ < 100, charge_dir < 0);
    return true;
}

BatteryGauge::Sample BatteryGauge::GetCachedSample() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!bsp_has_cap(BSP_CAP_BATTERY_GAUGE)) {
        // 串口应答过期不影响独立采集的供电状态。
        Sample fallback{};
        fallback.charge = sample_.charge;
        return esp_timer_get_time() <= voltage_valid_until_us_ ? sample_ : fallback;
    }
    return sample_;
}

bool BatteryGauge::GetCachedBatteryLevel(int& level, bool& charging, bool& discharging) const {
    const auto snapshot = battery_snapshot_.load(std::memory_order_acquire);
    if (!(snapshot & 0x100u)) {
        return false;
    }
    level = snapshot & 0xffu;
    charging = (snapshot & 0x200u) != 0;
    discharging = (snapshot & 0x400u) != 0;
    return true;
}

void BatteryGauge::ResetDisplay() {
    battery_snapshot_.store(0, std::memory_order_release);
    displayed_soc_ = -1;
    last_sample_us_ = 0;
    filter_primed_ = false;
    full_above_since_us_ = 0;
}

void BatteryGauge::ResumeFromStandby() {
    // 取消待机时，后台配置可能尚未完成，由初始化任务发布首次采样。
    if (initializing_) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ResetDisplay();
    if (!bsp_has_cap(BSP_CAP_BATTERY_GAUGE)) {
        sample_ = {};
    }
#if BOARD_BATTERY_USE_CHIP_SOC
    if (ready_ && sample_.chip_soc) {
        SampleBq27220();
        return;
    }
#endif
    sample_ready_at_us_ = esp_timer_get_time() + kStartupDelayUs;
}

// 限频与日志共用一个调用点，控制双芯片适配的固件开销。
bool __attribute__((noinline)) BatteryGauge::ReportError(const char* stage, int code, uint8_t reg) {
    const int64_t now = esp_timer_get_time();
    if (now >= next_error_us_) {
        ESP_LOGW(TAG, "addr=0x%02x stage=%s reg=0x%02x code=0x%x", addr_, stage, reg, static_cast<unsigned>(code));
        next_error_us_ = now + kRetryDelayUs;
    }
    return false;
}

bool BatteryGauge::TransferRegister(uint8_t reg, uint8_t* data, size_t size, bool write) {
    const esp_err_t err = write ? power_i2c_write_reg(&bus_, addr_, reg, data, size, kI2cTimeoutMs)
                                : power_i2c_write_read(&bus_, addr_, reg, data, size, kI2cTimeoutMs);
    if (err != ESP_OK) {
        if (++consecutive_err_ >= 5) {
            ready_ = false;
            battery_snapshot_.store(0, std::memory_order_release);
        }
        return ReportError(write ? "write" : "read", err, reg);
    }
    consecutive_err_ = 0;
    return true;
}

bool BatteryGauge::ReadU16(uint8_t reg, uint16_t* out) {
    uint8_t buf[2] = {0};
    if (!TransferRegister(reg, buf, sizeof(buf))) {
        return false;
    }
    *out = static_cast<uint16_t>(buf[0]) | (static_cast<uint16_t>(buf[1]) << 8);
    return true;
}

float BatteryGauge::FilterPush(float sample) {
    if (!filter_primed_) {
        for (int i = 0; i < kFilterSize; ++i) {
            filter_buf_[i] = sample;
        }
        filter_sum_ = sample * kFilterSize;
        filter_idx_ = 0;
        filter_primed_ = true;
        return sample;
    }
    filter_sum_ -= filter_buf_[filter_idx_];
    filter_buf_[filter_idx_] = sample;
    filter_sum_ += sample;
    filter_idx_ = (filter_idx_ + 1) % kFilterSize;
    return filter_sum_ / kFilterSize;
}

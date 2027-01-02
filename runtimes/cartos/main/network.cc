#include "network.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "host.h"
#include "infra/network/time/ntp_server.h"
#include "infra/network/wifi_radio.h"
#include "infra/time/time_service.h"
#include "ssid_manager.h"
#include "sysmgmt/power/policy/power_policy.h"
#include "wifi_scan_lease.h"
#include "wifi_station.h"

static constexpr const char* TAG = "Network";
static constexpr int64_t kSecond = 1000000;
static constexpr int64_t kLinger = 60 * kSecond;
static constexpr int64_t kConnectWait = 20 * kSecond;
static constexpr int64_t kShortWait = 2 * kSecond;    // 刚失败过，不让每个请求都等满
static constexpr int64_t kGiveUpFor = 20 * kSecond;
static constexpr int64_t kClockEvery = 6 * 3600 * kSecond;
static constexpr int64_t kClockRetry = 120 * kSecond;
static constexpr int kJoinMs = 20000;
static constexpr size_t kMostNetworks = 48;
static constexpr uint32_t kStack = 6 * 1024;  // 内部内存：要读写 NVS

static struct {
    TaskHandle_t task;
    void (*changed)(void*);
    void* changed_ctx;

    std::mutex mutex;  // 以下到空行
    cart_wifi_info_t now;
    std::vector<cart_wifi_info_t> networks;  // 在附近的，不含是否保存过
    std::vector<std::string> kept;
    mod_wifi_job_t job;
    bool has_job, has_result;
    cart_err_t result;

    std::atomic<int64_t> needed_until, failed_at;
    std::atomic<bool> suspended, clock_asked;
    int64_t clock_at;  // 下次校时，只在本任务中使用
} s;

static void Wake() {
    if (s.task != nullptr) xTaskNotifyGive(s.task);
}

static void Tell() { s.changed(s.changed_ctx); }

static bool ClockIsSet() { return time(nullptr) >= 1735689600; }  // 2025 年起才算

/* ---- 本任务 ---- */

static uint8_t Strength(int8_t rssi) { return rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : 1; }

static void ReadKept() {
    std::vector<std::string> kept;
    for (const auto& item : SsidManager::GetInstance().GetSsidList()) {
        if (cart_wifi_name_ok(item.ssid.data(), item.ssid.size())) kept.push_back(item.ssid);
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    s.kept = std::move(kept);
}

// 刷新期间不启动射频，与原固件一致：面板的数据流等不起。
static void WaitForPanel() {
    for (int i = 0; i < 100 && !host_panel_ready(); ++i) vTaskDelay(pdMS_TO_TICKS(20));
}

static cart_err_t Scan() {
    auto& station = WifiStation::GetInstance();
    WaitForPanel();
    if (station.Start() != ESP_OK || !WifiScanLease::TryAcquire("settings")) return CART_ERR_IO;
    esp_wifi_scan_stop();
    wifi_scan_config_t config = {};
    esp_err_t err = ESP_FAIL;
    // 正在连接时驱动不接受扫描，等它有结果。
    for (int i = 0; i < 20 && !s.suspended; ++i) {
        err = esp_wifi_scan_start(&config, true);
        if (err != ESP_ERR_WIFI_STATE) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    std::vector<cart_wifi_info_t> found;
    uint16_t count = 0;
    if (err == ESP_OK) err = esp_wifi_scan_get_ap_num(&count);
    if (err == ESP_OK && count != 0) {
        std::vector<wifi_ap_record_t> records(count);
        err = esp_wifi_scan_get_ap_records(&count, records.data());
        records.resize(err == ESP_OK ? count : 0);
        std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return a.rssi > b.rssi; });
        for (const auto& record : records) {
            const char* name = reinterpret_cast<const char*>(record.ssid);
            const size_t length = strnlen(name, CART_WIFI_NAME_MAX);
            if (!cart_wifi_name_ok(name, length) || found.size() == kMostNetworks) continue;
            cart_wifi_info_t info = {};
            memcpy(info.name, name, length);
            if (std::any_of(found.begin(), found.end(), [&](const auto& f) { return strcmp(f.name, info.name) == 0; })) continue;
            info.what = record.authmode == WIFI_AUTH_OPEN ? 0 : CART_WIFI_LOCKED;
            info.strength = Strength(record.rssi);
            found.push_back(info);
        }
    }
    WifiScanLease::Release();
    ESP_LOGI(TAG, "scan: %d, %u networks", int(err), unsigned(found.size()));
    if (err != ESP_OK) return CART_ERR_IO;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.networks = std::move(found);
    return CART_OK;
}

static cart_err_t JoinError(esp_err_t err, uint8_t reason, bool locked) {
    if (err != ESP_FAIL) return CART_ERR_IO;
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return CART_ERR_NOT_FOUND;
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_MIC_FAILURE:
        case WIFI_REASON_802_1X_AUTH_FAILED:
            return locked ? CART_ERR_DENIED : CART_ERR_IO;
        default:
            return CART_ERR_IO;
    }
}

static cart_err_t Join(const mod_wifi_job_t& job) {
    auto& kept = SsidManager::GetInstance();
    std::string key = job.key;
    bool known = false;
    if (key.empty()) {
        for (const auto& item : kept.GetSsidList()) {
            if (item.ssid != job.name) continue;
            key = item.password;
            known = true;
        }
    }
    WaitForPanel();
    uint8_t reason = 0;
    const esp_err_t err = WifiStation::GetInstance().TryConnect(job.name, key, kJoinMs, reason);
    if (err != ESP_OK) return JoinError(err, reason, !key.empty());
    s.failed_at = 0;
    const bool saved = known ? kept.SetDefaultSsid(job.name) : kept.AddSsid(job.name, key);
    if (!saved) ESP_LOGE(TAG, "network not kept");
    return saved ? CART_OK : CART_ERR_IO;
}

static cart_err_t Forget(const char* name) {
    auto& station = WifiStation::GetInstance();
    wifi_ap_record_t ap;
    const bool here = station.TryGetApInfo(ap) && strcmp(reinterpret_cast<const char*>(ap.ssid), name) == 0;
    if (!SsidManager::GetInstance().RemoveSsid(name)) return CART_ERR_IO;
    if (here) station.Stop();  // 连同驱动里记住的账号一起清掉，需要时重新启动
    return CART_OK;
}

static cart_err_t CarryOut(const mod_wifi_job_t& job) {
    switch (job.op) {
        case CART_WIFI_OP_SWITCH:
            return WifiStation::GetInstance().SetUserEnabled(job.on) == ESP_OK ? CART_OK : CART_ERR_IO;
        case CART_WIFI_OP_SCAN:
            return Scan();
        case CART_WIFI_OP_JOIN:
            return Join(job);
        case CART_WIFI_OP_FORGET:
            return Forget(job.name);
        default:
            return CART_ERR_INVALID;
    }
}

static void RunJob() {
    mod_wifi_job_t job;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.has_job) return;
        job = s.job;
        memset(&s.job, 0, sizeof(s.job));
    }
    const cart_err_t err = s.suspended && job.op != CART_WIFI_OP_SWITCH && job.op != CART_WIFI_OP_FORGET ? CART_ERR_IO : CarryOut(job);
    memset(job.key, 0, sizeof(job.key));
    ReadKept();
    if (job.op != CART_WIFI_OP_FORGET) NetworkUsed();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.has_job = false;
    s.has_result = true;
    s.result = err;
}

// 证书要核对日期，状态栏也要显示时间。
static void SetClock(bool connected) {
    const int64_t now = esp_timer_get_time();
    if (!connected || now < s.clock_at) return;
    s.clock_at = now + kClockRetry;
    const uint64_t revision = TimeServiceClockRevision();
    timeval value;
    const bool got = NtpServer::GetInstance().SyncTime(value);
    s.clock_asked = true;
    if (!got) return;
    if (TimeServiceApplyNetworkTime(value, revision, !ClockIsSet())) TimeServiceStoreRtc();
    s.clock_at = esp_timer_get_time() + kClockEvery;
}

static void Publish() {
    auto& station = WifiStation::GetInstance();
    cart_wifi_info_t now = {};
    wifi_ap_record_t ap;
    if (!station.IsUserEnabled()) {
        now.what = CART_WIFI_OFF;
    } else if (station.TryGetApInfo(ap)) {
        const char* name = reinterpret_cast<const char*>(ap.ssid);
        const size_t length = strnlen(name, CART_WIFI_NAME_MAX);
        now.what = CART_WIFI_CONNECTED;
        now.strength = Strength(ap.rssi);
        memcpy(now.name, cart_wifi_name_ok(name, length) ? name : "?", cart_wifi_name_ok(name, length) ? length : 1);
    } else {
        now.what = CART_WIFI_RESTING;
        std::lock_guard<std::mutex> lock(s.mutex);
        if (station.IsLinkInProgress() && !s.kept.empty()) now.what = CART_WIFI_CONNECTING;
    }
    bool news;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        // 信号每秒都在变，只有它变时隔得远一些才算。
        const int apart = std::abs(int(now.strength) - int(s.now.strength));
        news = now.what != s.now.what || strcmp(now.name, s.now.name) != 0 || apart > 1;
        if (news) s.now = now;
        news = news || s.has_result;
    }
    if (news) Tell();
}

static void Work(void*) {
    auto& station = WifiStation::GetInstance();
    auto& policy = PowerPolicy::GetInstance();
    bool held = false;
    ReadKept();
    Publish();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, held ? pdMS_TO_TICKS(500) : portMAX_DELAY);
        bool job;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            job = s.has_job;
        }
        const auto needed = [] { return !s.suspended && esp_timer_get_time() < s.needed_until; };
        // 占着网络期间电源策略不降频，也不会自己把它关掉。
        if (!held && (job || needed())) {
            policy.Acquire(PowerNeed::ForegroundNetwork);
            held = true;
        }
        RunJob();
        if (needed() && station.IsUserEnabled()) {
            bool any;
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                any = !s.kept.empty();
            }
            if (any && !station.IsConnected() && !station.IsLinkInProgress()) {
                WaitForPanel();
                if (const auto err = station.Start(); err != ESP_OK) ESP_LOGE(TAG, "start: %d", int(err));
            }
            SetClock(station.IsConnected());
        }
        if (held && !needed()) {
            station.PauseForLp();
            policy.Release(PowerNeed::ForegroundNetwork);
            held = false;
        }
        Publish();
    }
}

/* ---- mod_wifi 的接口，主任务 ---- */

static void Look(void*, cart_wifi_info_t* out) {
    std::lock_guard<std::mutex> lock(s.mutex);
    *out = s.now;
}

static bool IsKept(const char* name) {
    return std::any_of(s.kept.begin(), s.kept.end(), [&](const auto& k) { return k == name; });
}

static bool NetworkAt(void*, uint32_t index, cart_wifi_info_t* out) {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (index < s.networks.size()) {
        *out = s.networks[index];
        if (IsKept(out->name)) out->what |= CART_WIFI_KEPT;
        return true;
    }
    index -= s.networks.size();
    for (const auto& name : s.kept) {
        if (std::any_of(s.networks.begin(), s.networks.end(), [&](const auto& n) { return name == n.name; })) continue;
        if (index-- != 0) continue;
        *out = {};
        out->what = CART_WIFI_KEPT;
        memcpy(out->name, name.data(), name.size());
        return true;
    }
    return false;
}

static cart_err_t Begin(void*, const mod_wifi_job_t* job) {
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.has_job || s.has_result) return CART_ERR_BUSY;
        s.job = *job;
        s.has_job = true;
    }
    Wake();
    return CART_OK;
}

static bool Done(void*, cart_err_t* out) {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.has_result) return false;
    s.has_result = false;
    *out = s.result;
    return true;
}

const mod_wifi_port_t* NetworkPort(void) {
    static const mod_wifi_port_t port = {.ctx = nullptr, .look = Look, .network = NetworkAt, .begin = Begin, .done = Done};
    return &port;
}

void NetworkStart(void (*changed)(void*), void* ctx) {
    s.changed = changed;
    s.changed_ctx = ctx;
    s.now.what = WifiStation::GetInstance().IsUserEnabled() ? CART_WIFI_RESTING : CART_WIFI_OFF;
    if (xTaskCreate(Work, "network", kStack, nullptr, 3, &s.task) != pdPASS) {
        s.task = nullptr;
        ESP_LOGE(TAG, "no memory for the task");
    }
}

/* ---- 其他任务 ---- */

void NetworkUsed(void) { s.needed_until = esp_timer_get_time() + kLinger; }

static bool CanConnect() {
    if (s.suspended || !WifiStation::GetInstance().IsUserEnabled()) return false;
    std::lock_guard<std::mutex> lock(s.mutex);
    return !s.kept.empty();
}

bool NetworkWait(bool (*cancelled)(void*), void* ctx) {
    auto& station = WifiStation::GetInstance();
    const int64_t from = esp_timer_get_time(), failed = s.failed_at;
    const int64_t most = failed != 0 && from - failed < kGiveUpFor ? kShortWait : kConnectWait;
    while (CanConnect()) {
        NetworkUsed();
        // 时钟没有设置过时先等校时；校不了也试一次。
        if (station.IsConnected() && (ClockIsSet() || s.clock_asked)) {
            s.failed_at = 0;
            return true;
        }
        Wake();
        if (cancelled(ctx)) return false;
        if (esp_timer_get_time() - from >= most) {
            ESP_LOGW(TAG, "not connected after %d s", int(most / kSecond));
            if (most == kConnectWait) s.failed_at = esp_timer_get_time();
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

void NetworkSuspend(void) {
    s.suspended = true;
    s.needed_until = 0;
    Wake();
}

void NetworkResume(void) {
    s.suspended = false;
    Wake();
}

/* ---- 电源策略 ---- */

WifiRadio& WifiRadio::GetInstance() {
    static WifiRadio instance;
    return instance;
}

esp_err_t WifiRadio::PauseForSleep(bool) {
    WifiStation::GetInstance().PauseForLp();
    return ESP_OK;
}

// 唤醒后不急着连，要用时再说。
esp_err_t WifiRadio::ResumeFromSleep() { return ESP_OK; }

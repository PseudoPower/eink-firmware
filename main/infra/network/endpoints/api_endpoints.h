#pragma once

#include <string>

inline constexpr const char* kApiHost = "";
inline constexpr const char* kApiDefaultOtaUrl = "";
inline constexpr const char* kApiBookToolsUrl = "";
inline constexpr const char* kApiFontPackDownloadUrl = "";
inline constexpr const char* kApiProfileUrl = "";
inline constexpr const char* kApiProfileConfirmUrl = "";
inline constexpr const char* kApiProfileRebuildUrl = "";
inline constexpr const char* kApiResourceHost = "";
inline constexpr const char* kApiDictionariesUrl = "";
inline constexpr const char* kApiReadingSyncUrl = "";
inline constexpr const char* kApiPushResourcesHost = "";
inline constexpr const char* kApiPushResourcesNext = "";
inline constexpr const char* kApiPushResources = "";
inline constexpr const char* kApiLogUploadHost = "";
inline constexpr const char* kApiDeviceLogsPath = "";

inline std::string ApiDeviceLogsUploadUrl(const std::string& mac_id) {
    if (!kApiLogUploadHost[0] || !kApiDeviceLogsPath[0] || mac_id.empty()) {
        return {};
    }
    return std::string(kApiLogUploadHost) + kApiDeviceLogsPath + "?mac_id=" + mac_id;
}

inline bool ApiHasHost() {
    return kApiHost[0] != '\0';
}

inline bool ApiHasDefaultOtaUrl() {
    return kApiDefaultOtaUrl[0] != '\0';
}

inline std::string ApiUrl(const char* path, const char* host = kApiHost) {
    if (host == nullptr || host[0] == '\0' || path == nullptr || path[0] == '\0') {
        return std::string();
    }
    return std::string(host) + path;
}

inline std::string ApiPushResourcesNextUrl() {
    return ApiUrl(kApiPushResourcesNext, kApiPushResourcesHost);
}

inline std::string ApiPushResourcesUrl() {
    return ApiUrl(kApiPushResources, kApiPushResourcesHost);
}

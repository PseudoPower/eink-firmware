// The factory bootloader owns the sole application slot and OTA metadata.
#include "sysmgmt/update/firmware_update.h"

FirmwareUpdate& FirmwareUpdate::GetInstance() {
    static FirmwareUpdate instance;
    return instance;
}

void FirmwareUpdate::Initialize(bool (*)(), void (*)()) {}
void FirmwareUpdate::PrepareBoot() {}
bool FirmwareUpdate::VersionChecked() const { return true; }
bool FirmwareUpdate::CheckVersion() { return false; }
bool FirmwareUpdate::TrySdCard() { return false; }
bool FirmwareUpdate::RequestVersionCheck(std::function<bool()>, std::function<void(FirmwareCheckResult)>) {
    return false;
}
bool FirmwareUpdate::RequestManual(const std::string&) { return false; }
bool FirmwareUpdate::RequestFromUrl(const std::string&, const std::string&, const std::string&) { return false; }

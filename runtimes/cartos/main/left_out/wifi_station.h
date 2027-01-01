#pragma once

/** @brief 本固件尚无网络：电源策略看到的是用户从未启用的无线网络。 */
class WifiStation {
public:
    static WifiStation& GetInstance() {
        static WifiStation instance;
        return instance;
    }
    bool IsUserEnabled() const { return false; }
    bool IsLpPaused() const { return true; }
};

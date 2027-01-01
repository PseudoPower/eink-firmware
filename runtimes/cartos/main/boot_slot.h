#pragma once

// 双槽设备切回另一启动槽（平时是旧固件）的两条路，都不依赖卡带、字体和存储卡；单槽设备上不起作用：
// 按住 BOOT 键五秒，或者连续几次启动都没能画出桌面。

/** @brief 启动看守按键的任务，越早调用越好，此后一直有效。 */
void BootSlotWatchKey();

/** @brief NVS 可用后调用一次：登记本次启动，连续失败过多时切换并重启。 */
void BootSlotBegin();

/** @brief 桌面首帧落墨后调用：清除计数，并确认本镜像有效。 */
void BootSlotConfirm();

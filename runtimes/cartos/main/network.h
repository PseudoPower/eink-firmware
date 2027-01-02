#pragma once

/* 无线网络：平时关着，有人要用时才连上，用完一分钟后关掉。一个任务做所有会等待的事；
 * 设置里的 Wi-Fi 页面经 mod_wifi 的接口使用它，微信读书在自己的任务里调用 NetworkWait。 */
#include "mod_wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 主任务调用一次。有变化时在任意任务中调用 changed。 */
void NetworkStart(void (*changed)(void*), void* ctx);
const mod_wifi_port_t* NetworkPort(void);

/**
 * @brief 工作任务：需要网络，连不上时最多等二十秒。没有打开、没有保存过网络时立即返回 false。
 * @param cancelled 返回 true 时放弃等待
 */
bool NetworkWait(bool (*cancelled)(void*), void* ctx);
/** @brief 任意任务：刚用过网络，再保留一分钟。 */
void NetworkUsed(void);

/** @brief 主任务：待机前关掉网络，唤醒后不会自动打开。 */
void NetworkSuspend(void);
void NetworkResume(void);

#ifdef __cplusplus
}
#endif

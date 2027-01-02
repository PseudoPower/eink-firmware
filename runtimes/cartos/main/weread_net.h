#pragma once

/* libweread 在设备上的网络、账号存储与内存。需要网络时才连接。 */
#include "weread/weread_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 只调用一次。失败时返回 false。 */
bool WereadNetCreate(wr_hal_t* out);
/** @brief 任意任务：on 时正在进行和之后的请求立即结束。ctx 为 WereadNetCreate 给出的 ctx。 */
void WereadNetCancel(void* ctx, bool on);
/** @brief 同上，与 WereadNetCancel 互不影响：待机或借出存储卡期间。 */
void WereadNetHold(bool on);

#ifdef __cplusplus
}
#endif

#pragma once

#include <cstdint>

struct RuntimeLifecycleHooks;

/** @brief sysmgmt/ 对运行时的全部需求在 CartOS 下的实现。 */
const RuntimeLifecycleHooks& CartosRuntimeHooks();

/** @brief 绑定主任务并创建投递队列，须在 PowerLifecycleInit 之前调用。 */
void RuntimeBindMainTask();

/** @brief 主任务执行其他任务投递来的函数，返回是否执行过。 */
bool RuntimeRunPosted();

/** @brief 进入待机；已在待机时无操作。 */
void RuntimeEnterStandby();

/** @brief 重新读取存储卡是否可用，并交给 CartOS。 */
void RuntimeLookForCard();

/** @brief 桌面开始运行，允许待机，系统状态转为空闲。 */
class CartosRuntime {
public:
    static void MarkReady();
};

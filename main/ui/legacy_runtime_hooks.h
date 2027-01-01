#pragma once

struct RuntimeLifecycleHooks;

/** @brief 现网界面对系统管理层的实现，交给 PowerLifecycleInit()。 */
const RuntimeLifecycleHooks& LegacyRuntimeHooks();

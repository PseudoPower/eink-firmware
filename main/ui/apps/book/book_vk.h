#pragma once

#include "ui/common/runtime/input/vk_key_handler.h"

/** @brief 请求退回阅读应用首页 */
void RequestBackHome();

/** @brief 书库页按键描述 */
VkKeyScreenDesc BookAiLongPressDesc(ScreenFactory factory);

/** @brief 盖板长按连翻一步 */
bool BookPageRepeatStep(int page_delta);

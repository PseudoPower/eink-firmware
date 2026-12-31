#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Start the zero-LVGL minimalist E-Ink shell runtime directly on eink_bsp + ibreader (ABI V2).
 *        Spawns the dedicated minimal shell task and returns after bring-up.
 */
void MinimalShellApp_Run(void);

#ifdef __cplusplus
}
#endif

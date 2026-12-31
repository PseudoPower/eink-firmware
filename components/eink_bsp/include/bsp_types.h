#ifndef EINK_BSP_TYPES_H
#define EINK_BSP_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include <esp_err.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define EINK_BSP_CONTRACT_MAJOR 1u
#define EINK_BSP_CONTRACT_MINOR 0u

typedef enum {
    BSP_OK                = 0,
    BSP_ERR_FAIL          = -1,
    BSP_ERR_INVALID_ARG   = -2,
    BSP_ERR_INVALID_STATE = -3,
    BSP_ERR_NOT_SUPPORTED = -4,
    BSP_ERR_NOT_FOUND     = -5,
    BSP_ERR_NO_MEM        = -6,
    BSP_ERR_TIMEOUT       = -7,
    BSP_ERR_BUSY          = -8,
    BSP_ERR_IO            = -9,
    BSP_ERR_ABORTED       = -10
} bsp_err_t;

#ifdef ESP_PLATFORM
static inline bsp_err_t bsp_err_from_esp(esp_err_t err) {
    switch (err) {
        case ESP_OK:                return BSP_OK;
        case ESP_ERR_INVALID_ARG:   return BSP_ERR_INVALID_ARG;
        case ESP_ERR_INVALID_STATE: return BSP_ERR_INVALID_STATE;
        case ESP_ERR_NOT_SUPPORTED: return BSP_ERR_NOT_SUPPORTED;
        case ESP_ERR_NOT_FOUND:     return BSP_ERR_NOT_FOUND;
        case ESP_ERR_NO_MEM:        return BSP_ERR_NO_MEM;
        case ESP_ERR_TIMEOUT:       return BSP_ERR_TIMEOUT;
        default:                    return BSP_ERR_FAIL;
    }
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* EINK_BSP_TYPES_H */

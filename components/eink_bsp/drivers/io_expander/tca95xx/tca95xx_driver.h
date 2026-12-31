#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_err.h>
#include <esp_io_expander.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Create an esp_io_expander_t backed by PeripheralI2cBus for TCA9555/TCA95xx. */
esp_err_t Tca95xx_NewExpander(uint8_t addr, esp_io_expander_handle_t* out);

/** @brief Register the active board TCA95xx handle so BSP power drivers can access pins. */
void Tca95xx_SetActiveHandle(esp_io_expander_handle_t handle);

/** @brief Query whether the active board TCA95xx handle is registered. */
bool Tca95xx_IsReady(void);

/** @brief Borrow the active board TCA95xx handle (or NULL if unavailable). */
esp_io_expander_handle_t Tca95xx_GetHandle(void);

/** @brief Drive an output pin on the active TCA95xx handle. */
esp_err_t Tca95xx_SetPinLevel(uint8_t io_index, bool high);

/** @brief Read an input pin level from the active TCA95xx handle (20ms cache + 200ms error backoff). */
esp_err_t Tca95xx_GetPinLevelCached(uint8_t io_index, uint8_t* out_level);

/** @brief Configure the open-drain INT GPIO with pull-up for TCA95xx. */
esp_err_t Tca95xx_ConfigureIntGpio(gpio_num_t int_gpio);

#ifdef __cplusplus
}
#endif

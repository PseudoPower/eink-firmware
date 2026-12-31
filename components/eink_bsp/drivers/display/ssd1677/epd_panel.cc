#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "epd_panel.h"
#include "esp_lcd_panel_ssd1677.h"
#include "esp_lcd_ssd1677_commands.h"

#define TAG "EpdPanel"

esp_err_t EpdPanel_InitWithConfig(const ssd1677_panel_hw_cfg_t* cfg,
                                  esp_lcd_panel_io_handle_t* panel_io,
                                  esp_lcd_panel_handle_t* panel) {
    if (cfg == nullptr || panel_io == nullptr || panel == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    spi_bus_config_t buscfg = {};
    buscfg.mosi_io_num = cfg->pin_mosi;
    buscfg.miso_io_num = -1;
    buscfg.sclk_io_num = cfg->pin_sclk;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = SSD1677_PANEL_BUFFER_SIZE + 8;

    ESP_LOGD(TAG, "SSD1677: spi_bus_initialize...");
    esp_err_t err = spi_bus_initialize(cfg->spi_host, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    ESP_LOGD(TAG, "SSD1677: spi_bus_initialize ok");

    esp_lcd_panel_io_spi_config_t io_config = {};
    io_config.cs_gpio_num = cfg->pin_cs;
    io_config.dc_gpio_num = cfg->pin_dc;
    io_config.spi_mode = 0;
    io_config.pclk_hz = cfg->spi_clk_hz;
    io_config.trans_queue_depth = 10;
    io_config.lcd_cmd_bits = 8;
    io_config.lcd_param_bits = 8;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)cfg->spi_host, &io_config, panel_io),
                        TAG, "new_panel_io_spi failed");

    esp_lcd_ssd1677_config_t ssd1677_cfg = {
        .busy_gpio_num = cfg->pin_busy,
        .non_copy_mode = true,
        .use_fast_full_update = true,
    };
    esp_lcd_panel_dev_config_t panel_cfg = {};
    panel_cfg.reset_gpio_num = cfg->pin_rst;
    panel_cfg.vendor_config = &ssd1677_cfg;
    panel_cfg.flags.reset_active_high = false;

    // BUSY 脚 ISR 需要 GPIO ISR service
    ESP_LOGD(TAG, "SSD1677: gpio_install_isr_service...");
    esp_err_t isr_ret = gpio_install_isr_service(0);
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        return isr_ret;
    }
    ESP_LOGD(TAG, "SSD1677: gpio_install_isr_service ok (%s)", esp_err_to_name(isr_ret));

    ESP_LOGD(TAG, "SSD1677: new_panel...");
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_ssd1677(*panel_io, &panel_cfg, panel), TAG, "new_panel failed");
    ESP_LOGD(TAG, "SSD1677: new_panel ok");

    ESP_LOGD(TAG, "SSD1677: panel_reset...");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(*panel), TAG, "panel_reset failed");
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGD(TAG, "SSD1677: panel_reset ok");

    ESP_LOGD(TAG, "SSD1677: panel_init...");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(*panel), TAG, "panel_init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(*panel, true), TAG, "panel_invert_color failed");
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG, "SSD1677 ready %dx%d", SSD1677_PANEL_WIDTH, SSD1677_PANEL_HEIGHT);
    return ESP_OK;
}

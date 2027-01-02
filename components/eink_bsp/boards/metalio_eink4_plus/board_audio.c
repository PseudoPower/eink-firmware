/* 喇叭接在蓝牙音频芯片与 NS4150 功放之后。I2S 时钟由芯片提供，固定 16 kHz，
 * 每声道 32 位；芯片须先经串口切到本地喇叭模式，由上层负责。 */
#include "bsp_audio.h"

#include <driver/i2s_std.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "boards/metalio_eink4_plus/board_pins.h"
#include "drivers/display/epdiy/panel/epd_board_adapter.h"

#define RATE    16000u
#define BUFFERS 4u
#define FRAMES  320u /* 每个缓冲 20 ms */

static struct {
    i2s_chan_handle_t tx;
    SemaphoreHandle_t running; /* 第一个缓冲已播完 */
    StaticSemaphore_t running_store;
    bsp_audio_fill_cb_t fill;
    void *user;
} s_audio;

static bool on_sent(i2s_chan_handle_t channel, i2s_event_data_t *event, void *ctx) {
    (void)channel;
    (void)ctx;
    /* 单声道先写在缓冲开头，再从末尾展开成两个 32 位声道。 */
    int16_t *mono = (int16_t *)event->dma_buf;
    int32_t *slots = (int32_t *)event->dma_buf;
    s_audio.fill(s_audio.user, mono, FRAMES);
    for (size_t i = FRAMES; i-- > 0u;) {
        const int32_t sample = (int32_t)((uint32_t)(uint16_t)mono[i] << 16);
        slots[2u * i] = sample;
        slots[2u * i + 1u] = sample;
    }
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_audio.running, &woken);
    return woken == pdTRUE;
}

static bsp_err_t audio_stop(void *ctx) {
    (void)ctx;
    const esp_err_t amplifier = epd_board_adapter_pa_set(false);
    if (s_audio.tx != NULL) {
        (void)i2s_channel_disable(s_audio.tx);
        (void)i2s_del_channel(s_audio.tx);
        s_audio.tx = NULL;
    }
    return bsp_err_from_esp(amplifier);
}

static esp_err_t start_channel(void) {
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_SLAVE);
    channel.dma_desc_num = BUFFERS;
    channel.dma_frame_num = FRAMES;
    esp_err_t err = i2s_new_channel(&channel, &s_audio.tx, NULL);
    if (err != ESP_OK) {
        s_audio.tx = NULL;
        return err;
    }
    const i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = I2S_GPIO_UNUSED,
                     .bclk = BSP_PIN_I2S_BCLK,
                     .ws = BSP_PIN_I2S_WS,
                     .dout = BSP_PIN_I2S_DOUT,
                     .din = I2S_GPIO_UNUSED},
    };
    err = i2s_channel_init_std_mode(s_audio.tx, &std);
    if (err == ESP_OK) {
        err = i2s_channel_register_event_callback(s_audio.tx, &(i2s_event_callbacks_t){.on_sent = on_sent}, NULL);
    }
    return err == ESP_OK ? i2s_channel_enable(s_audio.tx) : err;
}

static bsp_err_t audio_start(void *ctx, bsp_audio_fill_cb_t fill, void *user) {
    if (fill == NULL) {
        return BSP_ERR_INVALID_ARG;
    }
    if (s_audio.tx != NULL) {
        return BSP_ERR_INVALID_STATE;
    }
    if (s_audio.running == NULL) {
        s_audio.running = xSemaphoreCreateBinaryStatic(&s_audio.running_store);
    }
    (void)xSemaphoreTake(s_audio.running, 0);
    s_audio.fill = fill;
    s_audio.user = user;
    bsp_err_t err = bsp_err_from_esp(start_channel());
    if (err == BSP_OK && xSemaphoreTake(s_audio.running, pdMS_TO_TICKS(200)) != pdTRUE) {
        err = BSP_ERR_TIMEOUT;
    }
    if (err == BSP_OK) {
        err = bsp_err_from_esp(epd_board_adapter_pa_set(true));
    }
    if (err != BSP_OK) {
        (void)audio_stop(ctx);
    }
    return err;
}

static const bsp_audio_ops_t s_ops = {.start = audio_start, .stop = audio_stop};
static bsp_audio_t s_speaker = {.ops = &s_ops, .ctx = NULL, .rate = RATE, .buffers = BUFFERS};

bsp_audio_t *bsp_audio_get(void) {
    return &s_speaker;
}

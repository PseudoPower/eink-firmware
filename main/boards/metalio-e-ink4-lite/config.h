#ifndef METALIO_E_INK4_LITE_CONFIG_H
#define METALIO_E_INK4_LITE_CONFIG_H

#include <driver/gpio.h>
#include "sdkconfig.h"

#define BOARD_HAS_CELLULAR_VOICE 0

#define AUDIO_INPUT_SAMPLE_RATE 16000   // 麦采样率
#define AUDIO_OUTPUT_SAMPLE_RATE 16000  // 喇叭采样率

#define AUDIO_I2S_MIC_GPIO_WS GPIO_NUM_43   // I2S 麦 WS
#define AUDIO_I2S_MIC_GPIO_DIN GPIO_NUM_17  // I2S 麦 DIN
#define AUDIO_I2S_SPK_GPIO_DOUT GPIO_NUM_7  // I2S 喇叭 DOUT
#define AUDIO_I2S_SPK_GPIO_BCLK GPIO_NUM_6  // I2S 喇叭 BCLK

#define BOARD_CELLULAR_UART_BAUD 2000000 // 蜂窝 UART 目标波特率
#define BOARD_CELLULAR_HAS_EXTERNAL_SIM 0 // 是否装配外置 SIM 卡座
#define BOARD_CELLULAR_INTERNAL_SIM_SLOT 1 // 内置 SIM 使用的模组通道
#define NT26_UART_PORT UART_NUM_1 // 蜂窝 UART，与蓝牙 UART2 分离
#define NT26_RX_PIN GPIO_NUM_11    // NT26 UART RX
#define NT26_TX_PIN GPIO_NUM_12    // NT26 UART TX
#define NT26_MRDY_PIN GPIO_NUM_21  // NT26 MRDY
#define NT26_SRDY_PIN GPIO_NUM_5   // NT26 SRDY

#define BOARD_BT_DEVICE_NAME "METALIO-E-INK4-LITE" // 蓝牙设备名称
#define BT_CHIP_WAKE_GPIO AUDIO_I2S_SPK_GPIO_BCLK // 蓝牙芯片 GPIO20，模式 4 下复用为低有效唤醒输入
#define BT_AUDIO_UART_PORT UART_NUM_2
#define BT_AUDIO_TX_PIN GPIO_NUM_48  // 蓝牙音频 UART TX
#define BT_AUDIO_RX_PIN GPIO_NUM_47  // 蓝牙音频 UART RX

#define BOOT_BUTTON_GPIO GPIO_NUM_0          // BOOT（IO0）
#define POWER_BUTTON_GPIO GPIO_NUM_3         // 电源键（开关机芯片）
#define TOUCH_BUTTON_GPIO GPIO_NUM_NC        // 未用物理触摸键
#define VOLUME_UP_BUTTON_GPIO GPIO_NUM_NC    // 音量+（蓝牙芯片）
#define VOLUME_DOWN_BUTTON_GPIO GPIO_NUM_NC  // 音量-（蓝牙芯片）

#define BOARD_BOOT_LONG_PRESS_MS 500    // BOOT与侧键长按阈值，毫秒
#define BOARD_POWER_LONG_PRESS_MS 3000  // 电源键关机阈值，毫秒

#define SDMMC_CLK_PIN GPIO_NUM_38   // SD CLK
#define SDMMC_CMD_PIN GPIO_NUM_40   // SD CMD
#define SDMMC_D0_PIN GPIO_NUM_39    // SD DAT0
#define SDMMC_DAT3_PIN GPIO_NUM_46  // SD DAT3/CD（S3 仅输入）；1-bit 模式须保持高，防止进入 SPI 模式

#define USB_OTG_DM_PIN GPIO_NUM_19  // USB OTG D-
#define USB_OTG_DP_PIN GPIO_NUM_20  // USB OTG D+

#define DISPLAY_WIDTH 800               // GDEM0397T81（SSD1677）面板宽度
#define DISPLAY_HEIGHT 480              // 面板高
#define DISPLAY_CONTENT_LEFT_INSET 0    // 内容左边距
#define DISPLAY_CONTENT_RIGHT_INSET 0   // 内容右边距
#define DISPLAY_CONTENT_TOP_INSET 0     // 内容上边距
#define DISPLAY_CONTENT_BOTTOM_INSET 0  // 内容下边距

#define EPD_SPI_HOST SPI3_HOST    // 墨水屏 SPI 主机
#define EPD_SPI_CLK_HZ 10000000   // 墨水屏 SPI 时钟
#define EPD_PIN_MOSI GPIO_NUM_8   // EPD MOSI
#define EPD_PIN_SCLK GPIO_NUM_14  // EPD SCLK
#define EPD_PIN_CS GPIO_NUM_45    // EPD CS
#define EPD_PIN_DC GPIO_NUM_13    // EPD DC
#define EPD_PIN_RST GPIO_NUM_18   // EPD RST
#define EPD_PIN_BUSY GPIO_NUM_9   // EPD BUSY

#define I2C_SDA_PIN GPIO_NUM_41  // I2C SDA
#define I2C_SCL_PIN GPIO_NUM_42  // I2C SCL

#define TOUCH_INT_GPIO GPIO_NUM_1  // 触摸 INT
#define TOUCH_I2C_HZ 400000        // CST816S Fast Mode 速率，赫兹


#define VIBRATION_MOTOR_GPIO GPIO_NUM_16                // 震动马达，高有效；禁止用 #if 与 GPIO_NUM_NC 比较
#define VIBRATION_MOTOR_PULSE_MS 35                     // 短震脉宽 ms
#define BOARD_VIBRATION_FEEDBACK_PULSE_MS {35, 50, 70}  // 弱、中、强触摸反馈脉宽，毫秒

#define TOUCH_VK_HOME_X 80   // HOME X，采用 CST816S 原生竖屏坐标（480×800）
#define TOUCH_VK_HOME_Y 900  // HOME Y
#define TOUCH_VK_PREV_X 400  // 上一页 X（盖板右）
#define TOUCH_VK_PREV_Y 900  // 上一页 Y
#define TOUCH_VK_NEXT_X 240  // 下一页 X（盖板中）
#define TOUCH_VK_NEXT_Y 900  // 下一页 Y

#define DISPLAY_MIRROR_X false  // 面板 X 镜像
#define DISPLAY_MIRROR_Y false  // 面板 Y 镜像

#define DISPLAY_CONTENT_W DISPLAY_HEIGHT  // 竖屏内容宽度
#define DISPLAY_CONTENT_H DISPLAY_WIDTH   // 竖屏内容高度

#define IO_EXPANDER_UART_ADDR 0x01 // 蓝牙芯片 UART 从机地址
#define IOX_PIN_SCREEN_SOCKET_PWR 10 // 蓝牙芯片 GPIO10，屏幕、SD 与触摸供电
#define IOX_PIN_PA 19 // 蓝牙芯片 GPIO19，功放高有效
#define IOX_PIN_VOLUME_DOWN 17 // 蓝牙芯片 GPIO17，音量减低有效
#define IOX_PIN_VOLUME_UP 18 // 蓝牙芯片 GPIO18，音量加低有效
#define IOX_PIN_TOUCH_RST 11 // 蓝牙芯片 GPIO11，触摸复位低有效
#define IOX_PIN_CELL_RESET 12 // 蓝牙芯片 GPIO12，蜂窝控制线
#define BOARD_STANDBY_KEY_POLL_US 20000 // 音量键可唤醒时的浅睡采样周期，微秒
#define BOARD_POWER_OFF_GPIO GPIO_NUM_15 // 开关机管理芯片脉冲输入

#define BOARD_CHARGE_STAT_GPIO GPIO_NUM_10 // CHG_STA/VBUS 电阻网络
#define BOARD_CHARGE_DONE_GPIO GPIO_NUM_44 // DONE，低电平表示充满
#define BOARD_CHARGE_USB_ABSENT_MAX_MV 400 // 无 USB 输入时检测电压上限，毫伏

#define BOARD_BATTERY_USE_CHIP_SOC 0             // 状态栏使用蓝牙电压换算
#define BOARD_BATTERY_FULL_MV 4330              // 通用线性换算上限，Lite 满电由 DONE 判定
#define BOARD_BATTERY_STEP_PERCENT 1            // 电量显示步长
#define BOARD_BATTERY_LINEAR 0                  // 状态栏按放电曲线换算
#define BOARD_BATTERY_DISCHARGE_MV {3300, 3481, 3565, 3624, 3663, 3702, 3757, 3828, 3919, 4021, 4211} // 与 Plus 同曲线，每10%取点，毫伏
#define BOARD_CHARGE_CURRENT_OPTIONS_MA {600}  // Lite 硬件固定 600mA，电源页仅这一档
#define BOARD_CHARGE_CURRENT_DEFAULT_MA 600   // 默认充电电流，毫安

#define BOARD_HAS_FRONTLIGHT 0                  // 前光硬件能力
#define BOARD_FRONTLIGHT_MAX_OUTPUT_PERCENT 10  // 前光各通道 PWM 占空比上限，百分比
#define BOARD_DISPLAY_GRAY_LEVELS 2             // 原生显示灰阶数，其他灰色使用抖点
#define BOARD_CPU_PERFORMANCE_MHZ {240, 240, 240} // 性能模式：特定场景、活跃、空闲，MHz
#define BOARD_CPU_NORMAL_MHZ {240, 240, 80}       // 正常模式：特定场景、活跃、空闲，MHz
#define BOARD_CPU_SAVING_MHZ {240, 80, 80}        // 省电模式：特定场景、活跃、空闲，MHz

#define BOARD_SUPPORTS_PAGE_WIPE 0  // 推白翻页能力

#define BOARD_REFRESH_PROFILE_MASK 1                       // 刷新档位位图：bit0清晰、bit1均衡、bit2快速
#define BOARD_REFRESH_PROFILE_DEFAULT 0                    // 默认刷新档位，保持持久化枚举值
#define BOARD_DISPLAY_FULL_REFRESH_MIN_INTERVAL_MS 0       // 周期全刷最短间隔，毫秒；0 表示不限制
#define BOARD_HAS_VCOM 0                                   // 支持读取和校准面板VCOM
#define BOARD_UI_FONT_SIZE 25                              // 本机系统界面字号
#define BOARD_UI_LARGE_FONT_SIZE 25                        // 大号内容及数值字号
#define BOARD_UI_EMPHASIS_NATIVE_BPP 0                     // 强调字体资源精度，0 表示直接合成加粗
#define BOARD_UI_CAPTION_FONT_SIZE 25                      // 辅助说明及紧凑区域字号
#define BOARD_READER_FONT_SIZE 25                          // 默认阅读字号
#define BOARD_READER_FONT_MIN 20 // 阅读矢量字号下限，像素
#define BOARD_READER_FONT_MAX 40                           // 阅读矢量字号上限
#define BOARD_READER_FONT_FILE "misans_25_2.ef"            // 默认阅读位图字体
#define BOARD_READER_MARGIN_MAX 64                         // Lite 屏幕尺寸覆盖：覆盖 sysmgmt/product_defaults.h 默认 128
#define BOARD_SUPPORTS_READING_THEME 0                     // 是否允许选择和恢复阅读主题

#define BOARD_WIFI_MAX_TX_POWER 0  // Wi-Fi 发射功率上限，0 不覆盖各模式原有配置，单位 0.25dBm

#endif  // METALIO_E_INK4_LITE_CONFIG_H

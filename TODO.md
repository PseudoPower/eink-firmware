# eink-firmware 演进与重构 TODO

本仓库由 `weread-firmware` 更名为 **`eink-firmware`**，定位从「在原厂固件内嵌微信读书」升级为 **面向 ESP32-S31（470，`684×1216` 16 灰阶并行屏）与 ESP32-S3（397，`480×800` 单色 SPI 屏）的纯粹、轻量级墨水屏硬件宿主固件**。

---

## 1. 五仓解耦架构对齐

整个阅读器生态拆分为严格单向依赖（DAG）的 5 个仓库：

1. **`inkbook`**（`PseudoPower/inkbook`）：`.ikb` / `.ikc` 二进制格式标准、`libikb` 编解码与合并器、`epub2ikb` / `txt2ikb` 等转换工具。
2. **`ibreader`**（`PseudoPower/ibreader`）：跨平台墨水屏排版与软光栅引擎、跨平台运行时抽象层（`PAL / infra`）、声明式墨水屏微 UI、预渲染线程池与开箱即用本地阅读器（支持插件挂载）。
3. **`libweread`**（`PseudoPower/libweread`）负责微信读书协议、登录续期、v2 存储和 `WRP/WRQ` 离线进度同步。开启 `WR_WITH_IKB` 后支持 `.wrz/.wrc → .ikc` 展开与 `book.ikb` 合并，SDK 始终不依赖 `ibreader`。
4. **`weread-app`**（`PseudoPower/weread-app`）同时依赖 `libweread` 和 `ibreader`，维护 `rd_source_weread`。独立客户端、动态插件和固件组件共用同一套阅读适配。
5. **`eink-firmware`**（本仓库）：**纯硬件 BSP + 系统管理 + `ibreader PAL` 硬件绑定 + 全新极简系统 UI**。

依赖方向见[五仓集成指南 D4（方案 B）](https://github.com/PseudoPower/inkbook/blob/main/docs/integration-weread.md)。固件提供 PAL 和应用挂载入口，直接复用 `weread-app` 的 Provider。

### 本仓接入与迁出待办
- [x] 引入 `external/inkbook`、`external/ibreader`、`external/weread-app` 子模块（与现有 `external/libweread` 对齐）。
- [x] 实现 `ibreader` `PAL` 的 ESP32 板级端口：
  - [x] FatFS 带锁随机读 + 浅睡卸卡 `DetachSd / ReattachSd` + 开机 `.ikc / .ikb` 原子恢复；
  - [x] PSRAM 大块缓冲分配器与内存水位守卫；
  - [x] 固件字库桥接（Flash `fontpack`、`10 MiB` XIP `ROM` 矢量字库、SD `.ef` 与 `.ttf` → `rd_font_t`）；
  - [x] 固件图像硬件/渐进式解码桥接（`DecodeImageToL8` → `rd_image_decoder_t`）；
  - [x] 显示与输入桥接：S31 `EPDiy`（4bpp 16 灰阶 + `DU/GC16`）与 S3 `SSD1677`（1bpp 二值快刷）+ 物理键/触控。
- [ ] 将现有耦合在固件内的微信读书代码迁出并退役：
  - [x] `WRP1/2/3` + `WRQ1` 防掉电进度同步与批量缓存体检逻辑下沉至 `libweread`；
  - [x] 复用 `weread-app` 的 `rd_source_weread`，由通用 Provider 处理目录、缺章和进度事件。
  - [x] P0 将扫码轮询、在线书架和封面同步迁回通用 Provider（板端 `weread_screen.cc` 已移除重复在线业务装饰器并直接挂载 `weread_provider_get()`，主机 ASan+UBSan 与 `470`/`470-reader`/`470-reader-single`/`397-reader` 全目标构建已通过；470/397 实机回归待验证，见[固件迁移与验收](docs/weread-provider.md)）。
  - [x] 验证休眠时先停止新任务，等待读写结束并释放文件句柄后再卸卡。唤醒后重新挂载，恢复阅读位置，确认旧任务的迟到通知不会刷新当前页面。
  - [x] 完成第二轮方案 B 复核与固件静态集成验收（P0-1/P0-2/P1-1/P1-2/P1-3/P2-1 及 Provider ABI V2：主机 PAL 故障注入 Test 5A–5F + 静态 ABI V2 与 `470`/`470-reader`/`470-reader-single`/`397-reader` 4 目标洁净构建已全部通过；470/397 实机结果保持 **待实机验证**，详见[固件迁移与验收](docs/weread-provider.md)与[总实现计划](docs/implementation-plan.md)）。
  - [ ] 补测慢网翻页、同书跨章迟到通知和落盘后尚未消费通知即休眠的 470、397 实机结果（主机模拟 `test_eink_pal_integration.py` Test 4A–4D 与完整固件构建已通过，470/397 实机待验证）。
  - [ ] 待 `weread-app` 与 `ibreader` 在 S31 实机验收通过后，删除 `main/business/weread/` 与 `main/ui/apps/weread/`（以及旧本地阅读器 `main/business/reader/`、`main/ui/apps/book/` 的重复排版管线）。

---

## 2. 清理原厂 Metalio 历史包袱（待专项推进）

当前仓库仍保留了大量原厂全功能分支（`470` / `397`）中与纯粹墨水屏阅读器无关的业务模块、资源与构建复杂度，后续统一清理：

- [ ] **移除云端绑定与对话/助手业务**：
  - `main/business/yunxin_binding/`、`main/infra/network/endpoints/cloudzao_endpoints.c`、`main/infra/network/device_config_client.cc`
  - `main/business/conversation/`、`main/ui/apps/assistant/`、`main/business/workbuddy/`、`main/ui/apps/workbuddy/`
  - `main/business/mcp_tool/`、`main/infra/protocols/`（WebSocket / MQTT / MCP Server）
  - `main/ui/common/drawing/a2ui/`
- [ ] **移除蜂窝通信、电话短信与音频/蓝牙子系统**：
  - `main/business/telephony/`、`main/business/sms/`、`main/ui/apps/{telephony,sms}/`、`nt26_board` / `uart_eth_modem`
  - `main/infra/audio/`、`main/sysmgmt/audio/`、`main/boards/common/audio/`、`main/business/{audiobook,bluetooth}/`
- [ ] **移除冗余应用与重资产**：
  - 原厂 `app_store` / `tools/elf_app/` 小游戏与工具集（评估是否保留 `components/elf_loader` 仅用于未来阅读器原生 C 插件，其余全部裁撤）
  - `checklist` / `weather` 等原厂附属卡片及 `main/assets/` 下未使用的图标、音频与多主题像素资源
- [ ] **精简构建配置与依赖**：
  - 收敛 `CMakeLists.txt` 与 `build_board.py`，不再维护「原厂全功能版 vs 阅读裁剪版」双轨条件分支，全仓统一为纯净阅读器固件（支持 `s31-470` 双槽/单槽 10M ROM 字库版，以及 `s3-397` 版）；
  - 清理 `managed_components` / `components/` 中不再需要的 `esp-opus`、`minimp3`、`esp-ml307` 等依赖，进一步释放 Flash 与静态 DIRAM。
- [ ] **清理原厂商标、专有资产与开源协议边界（2026-12-30 许可审计）**：
  > 根目录 `LICENSE` 为原厂 `CloudZao/Metalio-E-INK4-Plus`（基于 `78/xiaozhi-esp32`）的 **MIT**，但仅覆盖其有权许可的部分，**不能覆盖仓内第三方驱动、专有二进制和字体的原始协议**。`397`（SSD1677，Apache-2.0 / MIT）协议较干净；`470`（EPDiy）需重点处理前两项。
  - [ ] **处理 470 并行屏驱动 `EPDiy`（`LGPL-3.0`）**：`main/boards/common/display/epdiy/` 上游为 `vroland/epdiy`（LGPL-3.0），当前直接静态链接进 470 主固件且开启整机 LTO（`397` 的 `ssd1677` 不受影响）。若后续有闭源分发需求，二选一：
    - 方案 A（彻底解耦）：基于 ESP-IDF `esp_lcd`（Apache-2.0）重写 470 并行驱动，并核清/替换随 EPDiy 带入的内置波形（如 `epdiy_ED047TC2.h`；注：`my_gray8_gc16.h`/`gl16.h` 标注为 Apache-2.0）；
    - 方案 B（LGPL-3.0 合规保留）：开源对 EPDiy 本身的修改，附带 LGPL-3.0 + GPL-3.0 全文，将闭源部分拆为可重链接的目标文件/静态库 `.a` 并关闭跨边界 LTO，允许用户自行重链接刷入（不可用不可解锁的 Secure Boot 锁死）。
  - [ ] **处理触控芯片专有二进制 `ft6336u_v04_app.bin`**：`main/boards/common/input/touch/ft6336u/firmware/ft6336u_v04_app.bin` 为 FocalTech 供应商闭源固件，不受 MIT 覆盖；清理时评估设为 `BOARD_TOUCH_UPGRADE_ON_BOOT=0` 移除内嵌，或对外分发前向供应链取得合法授权。
  - [ ] **替换小米 `MiSans` 字体并移除仓内源 `.ttf`**：`MiSans-License.pdf` 为可撤销授权，且第 2(2)/(3) 条禁止改编/二次开发与单独再分发字体文件（当前 `tools/ttf-fonts/MiSans/` 存有原始 `.ttf`，且默认 `main/assets/fonts/font.fontpack` 将 MiSans 抽子集并与 Noto Emoji、Latin Modern Math 混包）。建议清理时统一换为 **SIL OFL-1.1** 字体（如思源黑体 / Noto Sans SC、霞鹜臻楷、遍黑体 Plangothic）重建默认字库并删除仓内 `MiSans` `.ttf`。
  - [ ] **清理拼音输入法词库（`CC BY-SA 4.0`）与历史脚手架**：`tools/ime/` 生成的词库派生自 `wordfreq 3.1.1`（CC BY-SA 4.0），虽不传染固件代码，但随包分发该词库须保持 CC BY-SA 4.0 并附带 `pinyin-licenses`；若无需原厂拼音词库则与 `tools/firmware-pocket-skill/` 等原厂历史目录一并评估清理。
  - [ ] **去除原厂商标与专属视觉/设备标识**：MIT 不含商标授权；清理所有 `Metalio`、`墨塔`、`CloudZao`、`WorkBuddy`、`百问` 文案、USB 描述符（如 `Metalio Ink SD`）、原厂图标与关机壁纸（`main/assets/device/`、`main/assets/embedded/`）。
  - [ ] **整理保留依赖的第三方许可声明（`THIRD_PARTY_LICENSES` /「关于」页）**：
    - `ESP-IDF`、`ssd1677`、`esp_lvgl_adapter`、`esp_lvgl_port`、`elf_loader`、`esp_tinyusb` 等（**Apache-2.0**）：保留版权声明、协议与 `NOTICE`；
    - `LVGL`、`TinyUSB`、`cJSON`、`QOI`、`stb_image`、`esp-wifi-connect`、`zlib`、`libpng`（**MIT / zlib / libpng-2.0**）：保留声明；确保 `sdkconfig` 不误开启 LVGL 可选的 `frogfs`（MPL-2.0）或 `vg_lite`（GPL）；
    - `espressif__freetype`（**FTL / GPLv2 双许可**）：闭源使用须选择 **FTL** 并在文档/「关于」页注明 FreeType 版权；
    - `espressif__esp_new_jpeg`（**ESPRESSIF MIT License**）：允许闭源商用但**仅限乐鑫芯片**（ESP32-S3 / S31 合规，迁移非乐鑫芯片需替换）；
    - 备注：`external/libweread` / `weread-app` 为自研代码无开源协议限制，但若面向公众公开商业售卖预装硬件，需另行评估微信读书服务条款与业务合规风险。

---

## 3. 去 Metalio 硬件绑定：`components/eink_bsp/` 仓内硬隔离与按需拆仓

借鉴 `crosspoint-reader` + `freeink-sdk` 的「机制与策略分离」架构，同时避免在当前高频清理期把 5 仓过早扩成 6 仓增加 submodule 同步成本，采取 **「先仓内组件级硬隔离，待条件成熟后再一键拆出独立 `eink-bsp` 仓」** 的两阶段节奏。正式版最小接口契约见 [docs/eink-bsp-contract.md](docs/eink-bsp-contract.md)（v1.0），分阶段实施排期见 [docs/implementation-plan.md](docs/implementation-plan.md)。

### 分层边界与单向依赖红线
- **`components/eink_bsp/`（硬件机制层，准独立 Repo）**：只包含 `BoardProfile`（纯硬件事实与能力位图）、板级 `board.cmake`、共享总线与 `s31_sleep` 芯片级睡眠适配、显示驱动（`ssd1677` / 可选 `epdiy` / 未来其他屏控）、物理输入/触控驱动、供电/休眠/电量计驱动、以及可选前光与 SD 块设备挂载。
  - **依赖红线**：仅允许依赖 ESP-IDF 原生硬件组件及可选屏驱组件；**严禁 `#include` 任何 `main/`、`lvgl`、`external/*`、`nvs*`、`esp_wifi*`、`esp_http*`、`esp_bt*` 头文件，严禁读取 NVS 用户偏好或引用产品宏**（`CONFIG_METALIO_*`、`CONFIG_PRODUCT_*`）；默认禁止内嵌闭源触控固件二进制。
- **`main/`（固件策略与产品层）**：保留 `sysmgmt/`（电源与休眠策略、`FlashAccessGuard` / `SdAccessTransaction` / `nvs_access` 事务仲裁、Wi-Fi/OTA、配置持久化、按键手势映射）、`infra/inkbook/`（`ibreader` PAL 硬件绑定）与 `ui/`（极简系统 UI）。
  - **调用红线**：业务与 UI 层只通过 `bsp_board_get_profile()`、`bsp_has_cap()`、`bsp_display_get()->ops->get_caps()` 等能力查询分支，不再直接出现 `#if CONFIG_BOARD_TYPE_*` 或 `#if CONFIG_DISPLAY_BACKEND_*`。

### 第一步：仓内硬隔离具体拆分清单
- [x] **建立 `components/eink_bsp/` 组件骨架与纯 C11 契约头文件**（Wave 5.1）：
  - 落地 `include/{bsp_types.h,bsp_profile.h,bsp_display.h,bsp_input.h,bsp_power.h}` 及可选扩展 `include/{bsp_frontlight.h,bsp_storage.h}`，严格对齐 [docs/eink-bsp-contract.md](docs/eink-bsp-contract.md)（Host 无 IDF `-std=c11 -Wpedantic -Werror` 与 C++20 语法自检通过）；
  - 将产品级默认值（阅读字号、页边距、默认语言、AP SSID、USB 厂商名、云服务配置）从 `main/boards/*/config.h` 迁回 `main/`，让板卡档案仅保留纯硬件事实与能力位图。
- [x] **改造构建系统，消除 `CMakeLists.txt` 二元硬分支**（Wave 5.2 & 5.4）：
  - 把 `main/CMakeLists.txt` 中 `if(_board_ssd1677) ... else() ...` 拆分为 `components/eink_bsp/Kconfig` + 每板独立的 `boards/<board>/board.cmake`（适配 `CMAKE_BUILD_EARLY_EXPANSION` 两阶段组件依赖展开，含 `LDFRAGMENTS` 与 `SOC_HOOKS`），并让 `build_board.py` 自动发现任意非 Metalio 板卡；
  - 给 `BOARD_COMMON_SRCS` 瘦身，把 Metalio 专属芯片驱动（`cx25601n`、`bq27220_soc`、`pcf8563`、`sc7a20h`、`tca9555/pca9555`、`cst816s/ft6336u`）改为仅由使用它们的 `board.cmake` 显式引入，做到未选中的驱动零编译。
- [x] **拆分「产品功能宏」与「硬件能力查询」**（Wave 5.3 & 5.4）：
  - 清理散落在 `settings_screen.cc`、`book_settings_sheet.cc`、`weread_screen.cc`、`epd_reader_aa.cc`、`wallpaper_frame.cc`、`user_config.cc`、`settings_frontlight_tab.cc`、`settings_test_*`、`bluetooth_audio.*`、`lv_adapter_display.h` 等处的全部 `#if CONFIG_BOARD_TYPE_*` / `#if CONFIG_DISPLAY_BACKEND_*`，替换为运行时 `bsp_has_cap()` / `bsp_display_caps_t` 能力查询与后端中立 `LVAdapterDisplay` 接口（`board_macro_ratchet` 0/0 清零）。
- [x] **迁出核心硬件子系统到 `components/eink_bsp/`**（Wave 5.2–5.4）：
  - **Bus & SoC**：将 `shared_i2c_bus` / `peripheral_i2c_bus` / `i2c_critical.lf` 与 `s31_sleep_sdk.cmake` 下沉至 `components/eink_bsp/{drivers/bus,soc/esp32s31}/`，暴露 `bsp_bus_quiesce_for_flash()` 供 `main/` `FlashAccessGuard` 维持 `Flash -> I2C -> NVS` 锁序；
  - **Display**：将 `main/boards/common/display/{ssd1677,epdiy}/` 下沉为 `bsp_display_ops_t` 后端实现（统一 `I1/I4/L8` 极性与默认竖屏坐标系，内置 DC 平衡/黑平衡）；刷新策略（周期全刷、翻页效果）、VCOM NVS 持久化与渲染桥接留在 `main/`；
  - **Input**：将 GPIO/IO 扩展器按键、`cst816s`/`ft6336u` 触控与盖板屏外虚拟键坐标转换下沉为 `bsp_input_ops_t`（对齐面板默认竖屏坐标系，消除 `book_vk.cc` 等处的板卡坐标硬编码，不泄漏越界触点）；手势识别与 BLE 翻页器留在 `main/`；
  - **Power**：将 `power_hw` 剥离功放/蜂窝/蓝牙/网络业务回调后下沉为 `bsp_power_ops_t`（含 `sleep_cancelled` 回调、`prepare_power_off` 与 `power_off` 拆分），并用 ESP-IDF SoC 能力宏（`SOC_PM_SUPPORT_EXT1_WAKEUP` / `SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP`）兼容跨芯片（S3/S31/C3/C6）；
  - **Frontlight & Storage**：将纯硬件前光 PWM 与 SDMMC/SDSPI 块设备挂载、停放及 TinyUSB MSC 切出为 `bsp_frontlight_ops_t` 与 `bsp_storage_ops_t`（`SdAccessTransaction` 与 `--wrap` 留在 `main/`）；
  - **Board 基类瘦身**：将 `main/boards/common/board/board.h` 中音频、摄像头、蜂窝、震动、前光、触控改为可选能力接口（默认 no-op/`nullptr`），并落地通用能力驱动 `BspGenericBoard`。
- [x] **补上边界防回退检查与第一块非 Metalio 验证板**（Wave 5.4；470/397 与 `generic_s3_spi_epd` 实机点亮均保持 **`待实机验证`**）：
  - 扩展 `tools/checks/check_dependencies.py`：禁止 `components/eink_bsp/` 反向依赖 `main/`、`lvgl`、`external/`、`nvs*`、`esp_wifi*`、`esp_http*`、`esp_bt*` 及产品宏（0 例外）；`main/` 中板型/屏控宏已归零（0/0 across 0 files）；Host 纯 C11/C++20 头文件语法门禁通过；
  - 落地首块非 Metalio ESP32-S3 3.97" SPI 验证板 `components/eink_bsp/boards/generic_s3_spi_epd/`（零 I2C/IO 扩展器/充电/电量计/RTC/IMU/触控/前光/EPDiy），完成 6 目标洁净构建与静态符号验收（实机点亮与硬件回归：**`待实机验证`**）。

### 第二步：何时抽为独立 `eink-bsp` 仓库（按需触发）
满足以下任一条件时，通过 `git subtree split -P components/eink_bsp` 独立建仓，主仓通过 `idf_component.yml` 或 submodule 接入（业务代码零改动）：
- 已稳定适配 ≥3 块不同厂商板卡，`eink_bsp` 四大契约基本收敛；
- 需要按不同权限/开源协议维护（如 `eink-bsp` 开源供社区贡献新板卡，上层整机固件闭源或商业发布）；
- 需要用同一套硬件 BSP 支撑第二个不同形态的产品固件。

---

## 4. 全新系统 UI 设计与实现（待专项讨论后动工）

在剥离原厂包袱后，放弃原厂厚重的 LVGL 多主题桌面卡片与深层设置页，围绕墨水屏物理特性重新设计一套**与 `ibreader` / `weread-app` 视觉和架构高度统一的全新极简系统 UI**：

- [ ] **交互与视觉设计讨论**（待与架构对齐后细化）：
  - 统一的纯墨水屏排版语言（高对比线框、零多余灰底残影、按物理屏幕宽高与 `1bpp / 4bpp` 自适应栅格、无滚动条离散翻页）；
  - 极简主入口 / 启动器（如：最近阅读直达 +「本地书库 `ibreader`」+「微信读书 `weread-app`」+「传书」+「系统设置」）；
  - 评估系统级页面（桌面、设置、虚拟键盘）是否完全脱离 LVGL，直接基于 `ibreader` 的墨水屏微 UI 画布构建，实现整机 **零 LVGL 依赖**。
- [ ] **核心系统功能页重做**：
  - [ ] Wi-Fi 扫描与轻量墨水屏密码输入键盘；
  - [ ] 传书中心（USB 虚拟 U 盘开关 + 局域网 Wi-Fi 网页/直连传书 `.ikb`）；
  - [ ] 显示与前光设置（冷暖前光、刷新档位、VCOM 校准入口、待机/关机锁屏壁纸）；
  - [ ] 字库管理（SD 卡 `.ttf / .ef` 预览 + 单槽 `10 MiB` `user_font` ROM 分区一键烧录）；
  - [ ] 电源、按键映射（含九宫格触控）、时间同步与本地 SD 卡固件升级。

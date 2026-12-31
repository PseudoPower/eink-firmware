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

## 2. 清理原厂 Metalio 历史包袱（Wave 6.1–6.2 已收口；实机回归待验证）

当前仓库已完成原厂全功能分支（`470` / `397`）无关业务裁剪与 2026-12-30 开源合规清理：

- [x] **移除云端绑定与对话/助手业务**（Wave 6.1）：
  - `main/business/yunxin_binding/`、`main/infra/network/endpoints/cloudzao_endpoints.c`、`main/infra/network/device_config_client.cc`
  - `main/business/conversation/`、`main/ui/apps/assistant/`、`main/business/workbuddy/`、`main/ui/apps/workbuddy/`
  - `main/business/mcp_tool/`、`main/infra/protocols/`（WebSocket / MQTT / MCP Server）
  - `main/ui/common/drawing/a2ui/`
- [x] **移除蜂窝通信、电话短信与音频/蓝牙子系统**（Wave 6.1）：
  - `main/business/telephony/`、`main/business/sms/`、`main/ui/apps/{telephony,sms}/`、`nt26_board` / `uart_eth_modem`
  - `main/infra/audio/`、`main/sysmgmt/audio/`、`main/boards/common/audio/`、`main/business/{audiobook,bluetooth}/`
- [x] **移除冗余应用与重资产**（Wave 6.1–6.2）：
  - 原厂 `app_store` / `tools/elf_app/` 小游戏与工具集、Windows 工具 `tools/a2i1/A2I1_GUI.exe` 与 `tools/firmware-pocket-skill/`
  - `checklist` / `weather` 等原厂附属卡片及 `main/assets/` 下未使用的天气、助手、待办、旧应用图标与原厂关机壁纸
- [x] **精简构建配置与依赖**（Wave 6.1）：
  - 收敛 `CMakeLists.txt` 与 `build_board.py`，统一为纯净 Wi-Fi 墨水屏阅读器固件（支持 `s31-470` 双槽/单槽 10M ROM 字库版、`s3-397`/`397-lite` 与 `generic_s3_spi_epd`）；
  - 清理 `managed_components` / `components/` 中不再需要的 `esp-opus`、`minimp3`、`esp-ml307` 等依赖，释放 Flash 与静态 DIRAM。
- [x] **清理原厂商标、专有资产与开源协议边界（2026-12-30 许可审计，Wave 6.2）**：
  > 根目录 `LICENSE` 为原厂 `CloudZao/Metalio-E-INK4-Plus`（基于 `78/xiaozhi-esp32`）的 **MIT**，仅覆盖其有权许可的部分；所有第三方组件、字体与驱动许可见根目录 [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) 与 [`LICENSES/`](LICENSES/)。
  - [x] **470 并行屏驱动 `EPDiy`（`LGPL-3.0`）方案 B 合规隔离**：`components/eink_bsp/CMakeLists.txt` 显式对 `eink_bsp` 关闭 `INTERPROCEDURAL_OPTIMIZATION` 并为全部 `drivers/display/epdiy/*.c` 追加 `-fno-lto`，附带 `LICENSES/{LGPL-3.0.txt,GPL-3.0.txt}` 与 [`components/eink_bsp/drivers/display/epdiy/README.md`](components/eink_bsp/drivers/display/epdiy/README.md) 重链接与修改说明（`397` 的 `ssd1677` 不受影响）。
    - [ ] *（可选未来硬件工作，待实机验证）* 方案 A：基于 ESP-IDF `esp_lcd`（Apache-2.0）重写 470 并行驱动并替换 EPDiy 内置波形。
  - [x] **移除触控芯片专有二进制 `ft6336u_v04_app.bin`**：已删除 `main/boards/common/input/touch/ft6336u/` 与 `BOARD_TOUCH_UPGRADE_ON_BOOT`，`verify_470.py`、`verify_single.py` 与 `check_dependencies.py` 强制门禁零残留。
  - [x] **替换小米 `MiSans` 字体并移除仓内源 `.ttf`**：已基于 **SIL OFL-1.1**（`LXGW ZhenKai` + `Noto Emoji`）与 **GUST Font License**（`Latin Modern Math`）重建 `main/assets/fonts/font.fontpack` 与 `main/ui/common/drawing/font/font_digits_160_2.c`，删除仓内全部 `MiSans` 源/派生文件并更新默认阅读字体与 `build_ofl_mixed.sh`。
  - [x] **清理拼音输入法词库（`CC BY-SA 4.0`）与历史脚手架**：已删除 `tools/ime/`、`tools/firmware-pocket-skill/`、`tools/a2i1/A2I1_GUI.exe` 与死链词典下载器 `main/business/ime/dictionary_download.*`；`screen_pinyin_input.cc` 保留用户自备 SD 词典加载并平滑回退 ASCII 键盘。
  - [x] **去除原厂商标与专属视觉/设备标识**：已替换 `reader-logo.png` 与中英/470/397 极简黑白墨水屏关机图，中和 `BOARD_USB_MANUFACTURER`/`BOARD_AP_SSID_PREFIX`（`InkBook`）、TinyUSB 描述符（`InkBook SD`）、工程名（`EInk-Reader-*`）与全部用户可见文案。
  - [x] **整理保留依赖的第三方许可声明（`THIRD_PARTY_LICENSES.md` /「关于」页 / CI 门禁）**：已落地根目录 `THIRD_PARTY_LICENSES.md` 与 `LICENSES/{LGPL-3.0.txt,GPL-3.0.txt,OFL-1.1.txt}`，明确 FreeType **FTL** 选型、`espressif__esp_new_jpeg` 乐鑫芯片限定、`LVGL` 禁用 `frogfs`/`vg_lite`（由 `verify_470.py`/`verify_single.py` 校验），并在设置「关于」页展示精简许可声明。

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

### 第二步：何时抽为独立 `eink-bsp` 仓库（按需触发；拆仓包与脚本已就绪）
- [x] **独立仓库元数据、宿主契约测试与一键拆仓脚本已就绪（Wave 7.2）**：
  - `components/eink_bsp/` 已补齐独立消费所需的 [`idf_component.yml`](components/eink_bsp/idf_component.yml)（`1.0.0`，`idf >=6.1.0,<6.2.0`，支持 `esp32s3`/`esp32s31`，已验证离线 ESP-IDF v6.1 重配与构建零网络告警）、[`README.md`](components/eink_bsp/README.md)、[`LICENSE`](components/eink_bsp/LICENSE)（MIT + `drivers/display/epdiy/` 可选 LGPL-3.0 Scheme B 与 `my_gray8_*` Apache-2.0 声明）以及纯 C11+C++20 宿主契约测试套件 [`components/eink_bsp/test_host/run_host_tests.sh`](components/eink_bsp/test_host/run_host_tests.sh)（4 块内置板卡 + ASan/UBSan + `<512 B` 栈帧门禁全部通过）；
  - 已提供一键拆仓验证脚本 [`tools/firmware/split_eink_bsp.sh`](tools/firmware/split_eink_bsp.sh)（支持 `--verify-worktree` 预提交校验、`--dry-run` 无分支子树归档校验与 `--branch <name>` 本地拆仓分支生成）。

满足以下任一条件时，直接执行 `tools/firmware/split_eink_bsp.sh --branch eink-bsp-split` 独立建仓，主仓通过 `idf_component.yml` 或 submodule 接入（业务代码零改动）：
- 已稳定适配 ≥3 块不同厂商板卡，`eink_bsp` 四大契约基本收敛；
- 需要按不同权限/开源协议维护（如 `eink-bsp` 开源供社区贡献新板卡，上层整机固件闭源或商业发布）；
- 需要用同一套硬件 BSP 支撑第二个不同形态的产品固件。

---

## 4. 全新系统 UI 设计与实现（Wave 7.1 零 LVGL 实现已收口；实机点亮与视觉打磨待实机验证）

在剥离原厂包袱后，放弃原厂厚重的 LVGL 多主题桌面卡片与深层设置页，围绕墨水屏物理特性重新设计并落地了一套**与 `ibreader` / `weread-app` 视觉和架构高度统一的全新零 LVGL 极简系统 UI**（完整设计规范与实测数据见 [docs/minimal-ui-design.md](docs/minimal-ui-design.md)）：

- [x] **零 LVGL 极简交互语言与多 Provider 架构定稿并落地（Wave 7.1）**：
  - 统一纯墨水屏排版语言（纯黑白高对比线框、零多余灰底残影、按 `bsp_panel_geometry_t` / `bsp_has_cap()` / `bsp_display_caps_t` 运行时自适应裁剪、零滚动条离散翻页、触控与纯物理按键一等公民对等操作）；
  - 极简主入口 / 书源切换器直接基于 `ibreader` `ibr_shell`（ABI V2）挂载 3 个 Provider：`本地书库`（`ibr_local_provider_get`）+ `微信读书`（`weread_provider_get`）+ `系统中心`（纯 C11 `<512 B/fn` 栈帧的 `minimal_system_provider_get`，含「继续阅读」直达入口）；
  - 落地 `main/ui/minimal/minimal_font_pal.{h,cc}` 与 `minimal_shell_app.{h,cc}`，新增 `470-minimal` / `397-minimal` / `generic_s3_spi_epd-minimal` 构建配置：App Flash 实测缩减 **43.5%–44.8%**（`470-minimal` `2,062,464 B` `-44.6%`，`397-minimal` `1,849,456 B` `-44.8%`，`generic_s3_spi_epd-minimal` `1,826,464 B` `-43.5%`），`lv_*` / `esp_lv_*` 符号全部归零（**`0` 个**），主机 `test_minimal_ui.py`（ASan+UBSan，3 真实 BSP 档案）全过且 0 泄漏。
- [x] **六大核心系统功能页零 LVGL 实现（Wave 7.1）**：
  - [x] Wi-Fi 扫描与离散分页 ASCII 密码键盘（95 个可打印 ASCII 字符全覆盖、4 键纯物理按键设备可用）；
  - [x] 传书中心（按 `BSP_CAP_USB_MSC` 条件显示 USB 虚拟 U 盘安全切换 + 局域网 Wi-Fi HTTP 网页传书 `.ikb` / 字体）；
  - [x] 显示与前光设置（按 `BSP_CAP_FRONTLIGHT*` / `BSP_CAP_VCOM_CALIB` 条件裁剪冷暖前光、刷新档位、VCOM 校准与待机/关机锁屏壁纸）；
  - [x] 字库管理（SD 卡 `.ttf/.otf/.ef` 扫描切换 + 单槽 `10 MiB` `user_font` ROM 分区一键 CRC32 烧录与清除）；
  - [x] 电源、按键映射（含阅读页九宫格触控）、SNTP 时间同步、本地 SD 卡固件升级（`0xE9` 镜像校验 + 二次确认）与关于/开源许可声明页。
- [ ] **真机硬件验收与视觉/交互细化打磨（`待实机验证`）**：
  - 在 470（S31 `684×1216` 4bpp）、397（S3 `480×800` 1bpp）与 `generic_s3_spi_epd`（S3 纯按键）实机烧录验证点亮效果、刷新残影与排版留白、Wi-Fi 键盘输密、USB/Wi-Fi 传书、前光/VCOM 调节、待机唤醒与本地 SD OTA，并据此迭代视觉细节。

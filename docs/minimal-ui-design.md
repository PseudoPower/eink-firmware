# 零 LVGL 极简墨水屏系统 UI 设计与实现规范（Track D · Wave 7.1）

> **状态**：设计定稿 + 纯 C11 系统 Provider / 零 LVGL 运行时 / Host ASan+UBSan / 3 目标洁净构建已验收（2026-12-31）；**全部真机点亮与交互回归保持 `待实机验证`**。  
> **关联文档**：[eink-firmware 演进 TODO](../TODO.md)（§4）· [总实现计划](implementation-plan.md)（§6 Wave 7）· [`eink_bsp` 硬件契约 v1.0](eink-bsp-contract.md) · [第三方开源许可清单](../THIRD_PARTY_LICENSES.md)

---

## 1. 墨水屏视觉与交互语言

剥离原厂厚重的多主题 LVGL 卡片桌面后，全新极简系统 UI 直接面向电子纸物理刷新特性设计，与 `ibreader` / `weread-app` 共用同一套极简排版与软光栅管线：

1. **高对比纯黑白线框，零多余灰底残影**：
   - 列表项、卡片、弹窗、按钮全部采用纯白底（`0xFF`）+ 1–2 px 纯黑线框（`0x00`），选中态以反色黑底白字表达，杜绝半透明渐变、阴影扩散与大面积浅灰填充造成的局部残影。
   - 1bpp 面板（`BSP_PIXFMT_I1`，如 397 / `generic_s3_spi_epd`）直出二值快刷；4bpp 面板（`BSP_PIXFMT_I4`，如 470）仅在正文插图/封面/二维码场景切入 `GL16/GC16`，普通列表与打字全程走 `DU` 极速单色刷新。
2. **零滚动条离散分页**：
   - 所有系统页面与书架均采用固定每页条数离散翻页（封面卡片 `5` 项/页，紧凑系统列表 `10` 项/页），底部固定 `< 上一页   P / N   下一页 >` 页码条，彻底消除滚动动画与滑动重绘抖动。
3. **纯硬件几何与能力驱动，零板型宏**：
   - 版式与像素格式完全由 `bsp_board_get_profile()->panel`（`width`、`height`、`insets`、`dpi`、`ui_scale_pct`）及 `bsp_display_caps_t`（`native_format`、`gray_levels`、`supports_vcom`、`controller_name`）决定，**严禁**出现任何 `#if CONFIG_BOARD_TYPE_*` 或 `#if CONFIG_DISPLAY_BACKEND_*`。
   - 所有硬件相关菜单项按 `bsp_has_cap()` 运行时自动裁剪：
     - 无 `BSP_CAP_FRONTLIGHT`：自动隐藏亮度调节，入口标题自动收敛为「显示与刷新」；
     - 无 `BSP_CAP_FRONTLIGHT_WARM`：自动隐藏冷暖色温行；
     - 无 `BSP_CAP_VCOM_CALIB` 或 `!disp_caps.supports_vcom`：自动隐藏 VCOM 校准行；
     - 无 `BSP_CAP_USB_MSC`：传书中心自动隐藏 USB 虚拟 U 盘开关，仅保留局域网 Wi-Fi 传书；
     - 无 `BSP_CAP_SD_CARD`：自动隐藏本地 SD 固件升级与 SD 字库扫描入口。
4. **触控与纯物理按键一等公民对等操作**：
   - 触控板卡支持点击、左右滑翻页（`≥ 48 px` 映射为 `IBR_KEY_NEXT`/`PREV`）以及阅读页九宫格触控；
   - 无触控纯按键板卡（如 `generic_s3_spi_epd`）仅凭 `PREV` / `NEXT` / `SELECT` / `BACK`（及可选 `MENU` / `HOME`）即可走通全部系统设置、离散分页 ASCII 键盘输密码、传书开关与书源切换。

---

## 2. 零 LVGL 架构（`eink_bsp` 直连 `ibr_shell` ABI V2）

启用 `CONFIG_EINK_MINIMAL_UI=y` 后，应用层彻底移除 `lvgl`、`esp_lvgl_adapter`、`esp_lvgl_port`、`esp_mmap_assets`、`esp-wifi-connect` 及全部 `main/ui/apps/*` 旧 LVGL 页面；`app_main()` 直接进入 `MinimalShellApp_Run()`：

```mermaid
flowchart TD
    subgraph BSP["components/eink_bsp (纯硬件机制层, 0 逆向依赖)"]
        PROF["bsp_profile\n(BoardProfile / caps)"]
        DISP["bsp_display\n(I4 EPDiy / I1 SSD1677)"]
        INP["bsp_input\n(Keys / Touch / Cover VK)"]
        PWR["bsp_power\n(Sleep / Battery / Off)"]
        FL["bsp_frontlight\n(Optional Cool/Warm PWM)"]
        STO["bsp_storage\n(SDMMC / Park / USB MSC)"]
    end

    subgraph PAL["main/infra/inkbook + main/ui/minimal/minimal_font_pal"]
        MEM["ibr_pal_mem_esp32\n(PSRAM 水位守卫)"]
        FS["ibr_pal_fs_esp32\n(SdAccessTransaction / detach_all)"]
        TASK["ibr_pal_task_esp32\n(ibr_io + ibr_pre)"]
        IMG["ibr_pal_image_esp32\n(DecodeImageToL8, 零 LVGL)"]
        FONT["minimal_font_pal\n(Flash font_data EFNT + FreeType/ROM)"]
    end

    subgraph SHELL["external/ibreader · ibr_shell (ABI V2 多 Provider 宿主)"]
        P0["Provider 0: ibr_local_provider_get()\n本地书库 (.ikb)"]
        P1["Provider 1: weread_provider_get()\n微信读书 (weread-app)"]
        P2["Provider 2: minimal_system_provider_get()\n极简系统中心 (纯 C11 < 512 B 栈)"]
    end

    APP["main/ui/minimal/minimal_shell_app.cc\n(零 LVGL 宿主循环 + Wi-Fi / HTTP / SNTP / SD OTA / NVS)"]

    BSP --> APP
    PAL --> APP
    APP --> SHELL
    DISP -. "I4/I1 直推 submit()+wait()" .-> SHELL
    INP -. "Key/Tap/Swipe 队列直入" .-> SHELL
```

### 关键模块职责边界
- **`main/ui/minimal/minimal_system_provider.{h,c}`**：纯便携 C11（`-std=c11 -Wall -Wextra -Werror -Wframe-larger-than=512`），**零 LVGL 头、零 ESP-IDF 头、零板型宏**；实现 `IBR_PROVIDER_API_V2`（含 `struct_size` 与 `prepare_shutdown`），通过 `minimal_sys_ops_t` 回调表、`const bsp_board_profile_t *` 与 `bsp_display_caps_t` 驱动全部 6 大系统模块；所有缓冲均位于堆分配上下文，单函数栈帧严格 `< 512 B`。
- **`main/ui/minimal/minimal_font_pal.{h,cc}`**：零 LVGL `rd_font_t` 实现；UI 与回退正文零拷贝读取 Flash `font_data` 分区 EFNT（`font_loader.c` + `font_bitmap_expand.h`），阅读矢量字库直连 FreeType（`ttf_face.cc`）与单槽 `10 MiB` `user_font` XIP 分区（`rom_font.cc`），待机卸载 SD 前自动关闭全部 SD 字体句柄。
- **`main/ui/minimal/minimal_shell_app.{h,cc}`**：严格按 [eink-bsp-contract.md](eink-bsp-contract.md) §4.1 时序完成冷启动、浅睡挂起（`ibr_shell_suspend` → `SdAccessQuiesce` → `bsp_storage->park_for_sleep` → `bsp_frontlight->force_off` → `bsp_input->sleep` → `bsp_display->sleep` → `bsp_power->prepare/enter_light_sleep`）与 Fail-Closed 唤醒恢复。

---

## 3. 六大系统功能页与交互流规范（对齐 `TODO.md` §4）

### 3.1 极简主入口与书源切换（Launcher / Provider Switcher）
- `ibr_shell` 挂载全部 3 个 ABI V2 Provider：`本地书库`（0）、`微信读书`（1）、`系统中心`（2）。
- 任意页面顶部工具栏自动展示 `[书源 N/3]` 切换按钮（实体键 `IBR_KEY_HOME` 同样一键轮换）；进入「系统中心」首页时：
  - 若本地书库存在书籍，首行提供 **「继续阅读: \<书名\>」** 直达快捷入口；
  - 其余行按硬件能力动态列出：`Wi-Fi 与网络`、`传书中心`、`显示与前光`（无前光时为 `显示与刷新`）、`字库管理`、`电源、按键与时间`、`本地固件升级`、`关于与开源许可`；
  - 顶部工具栏提供 `[待机]` 与 `[刷新]`。

### 3.2 Wi-Fi 扫描与离散分页 ASCII 密码键盘
- **热点列表（`MINIMAL_SYS_PAGE_WIFI_LIST`）**：工具栏 `[扫描]` `[断开]` `[返回]`；首行展示当前连接状态与 IP，其下列出扫描到的 AP（SSID、开放/加密徽章、RSSI dBm）。选中开放热点直接连接；选中加密热点进入离散密码键盘。
- **离散分页 ASCII 键盘（`MINIMAL_SYS_PAGE_WIFI_KB`）**：
  - 顶部工具栏提供 7 个 1 键直达动作：`[a-z]` `[A-Z]` `[0-9]` `[!@#]` `[退格]` `[清空]` `[连接]`，并在状态栏实时预览当前输入 `[Pass!123]`；
  - 列表前 3 行为纯按键友好入口：`Row 0: 确认连接: <SSID>`、`Row 1: 切换字符页 (小写/大写/数字/符号)`、`Row 2: 退格删除`，使 4 键设备无需 `MENU` 键也能完成全部字符集切换与提交；
  - `Row 3..` 为当前字符集的离散字符行，覆盖全部 95 个可打印 ASCII 字符（`a-z` 26、`A-Z` 26、`0-9` 10、符号与空格 33），每页 10 行离散翻页，零滚动条，且固定 `heading` 保证连续输入时焦点不回弹至首行。

### 3.3 传书中心（`MINIMAL_SYS_PAGE_TRANSFER`）
- **USB 虚拟 U 盘（仅 `BSP_CAP_USB_MSC` 置位时显示）**：切换开启前强制执行 `ibr_shell_suspend` → `minimal_font_pal_suspend_sd` → `SdAccessQuiesce` → 等待 `SdAccessIsIdle()`，再调用 `bsp_storage->ops->usb_msc_enable`；关闭后收回块设备并重新挂载恢复 `ibr_shell`。
- **局域网 Wi-Fi 传书（所有板卡可用）**：按需启停轻量 `esp_http_server`（端口 80，`GET /` 极简纯 HTML 上传页 + `POST /upload?name=<filename>`），`.ikb` 原子写入 `/sdcard/books/`，`.ttf/.otf/.ef` 原子写入 `SD_PATH_FONT_SRC`，界面显示 `http://<IP>/` 地址。

### 3.4 显示与前光控制（`MINIMAL_SYS_PAGE_DISPLAY`）
- **前光亮度（±10%）**：仅 `BSP_CAP_FRONTLIGHT` 置位时显示，经 `bsp_frontlight->ops->set_output()` 下发并写 NVS。
- **冷暖色温（±10%）**：仅 `BSP_CAP_FRONTLIGHT` 且 `BSP_CAP_FRONTLIGHT_WARM` 同时置位时显示。
- **刷新档位**：循环切换 `极速 (Fast)` / `均衡 (Balanced)` / `清晰 (Clear)`，控制 `PalDisplayPresent()` 映射至 `bsp_refresh_mode_t` 并持久化 NVS。
- **VCOM 校准（±10 mV）**：仅 `BSP_CAP_VCOM_CALIB` 且 `disp_caps.supports_vcom` 均为真时显示，范围自动钳位在 `[min_vcom_mv, max_vcom_mv]` 并经 `bsp_display->ops->set_vcom_mv()` 生效。
- **待机/关机壁纸**：循环切换 `极简时钟` / `书籍封面` / `纯白留白`。
- **面板规格只读行 + 工具栏 `[全刷清屏]`**：展示 `<W>x<H> <I4/I1> <controller_name>`。

### 3.5 字库管理（`MINIMAL_SYS_PAGE_FONTS` & `FONT_MODAL`）
- 扫描 `SD_PATH_FONT_SRC`（`.ttf/.otf`）与 `SD_PATH_FONTS`（`.ef`），标注文件大小、当前生效状态与 ROM 烧录状态。
- 当分区表包含 `10 MiB` `user_font` 分区（`RomFontSupported() == true`）时：
  - 首行展示 `10 MiB ROM 字库槽 (user_font)` 状态，工具栏提供 `[清除ROM]`；
  - 选中 `.ttf/.otf` 弹出确认模态框，可选择 `[设为阅读字体]` 或 `[烧录至 ROM]`（先释放 `minimal_font_pal` ROM XIP 映射，再在内部 DRAM 栈任务执行 `RomFontInstallFromFile()` CRC32 校验烧录并切换 `@rom.ttf`）。

### 3.6 电源、按键映射、时间同步、本地 SD OTA 与关于
- **电源与时间（`MINIMAL_SYS_PAGE_POWER`）**：无操作自动待机档位（`1 分钟` / `3 分钟` / `5 分钟` / `10 分钟` / `从不`）、翻页按键方向（`默认方向` / `左手翻转`，阅读页同时支持 `ibr_shell` 九宫格触控）、SNTP 网络时间同步（`esp_sntp`）、立即进入待机（浅睡）。
- **本地 SD 固件升级（`MINIMAL_SYS_PAGE_OTA_MODAL`）**：检测 SD 根目录 `/sdcard/firmware.bin`（及 `update.bin` / 兼容名）的 ESP 镜像魔数 `0xE9`，弹窗展示文件名与大小并经用户二次确认后流式写入 `esp_ota_get_next_update_partition()` 并校验重启。
- **关于与开源许可（`MINIMAL_SYS_PAGE_ABOUT`）**：动态展示 `profile->board_id`、固件版本、面板几何与控制器名，并输出与 [THIRD_PARTY_LICENSES.md](../THIRD_PARTY_LICENSES.md) 对齐的精简许可声明（FreeType 2 **FTL** 选型声明、SIL OFL-1.1 / GFL 字体、Apache-2.0 / MIT / Espressif MIT 基础库；**仅当并行屏 `EPDiy` 时展示 LGPL-3.0 Scheme B 非 LTO 声明**）。

---

## 4. 实测 Flash 体积与零 LVGL 符号节省对比（ESP-IDF v6.1 洁净构建）

以下数据均来自同一提交树下 ESP-IDF v6.1 空构建目录（`/tmp/eink-w71-*`）的实测 `.bin` 大小、`esptool image-info` 与 `nm -C --defined-only` 符号统计：

| 目标板卡 / SoC / 面板 | 既有 LVGL 固件 App `.bin` | 零 LVGL 极简固件 App `.bin` | App 体积节省 | 附带 `resources` 分区节省 | 合计 Flash 节省 | LVGL 符号数 (`lv_*` / `esp_lv_*`) | 5 MiB 分区剩余率 |
|---|---:|---:|---:|---:|---:|---:|---:|
| **470** (`metalio_eink4_plus` · ESP32-S31 · `684×1216 I4` EPDiy) | `3,720,976 B` (`3.55 MiB`) | **`2,062,464 B`** (`1.97 MiB`) | **`-1,658,512 B` (`-44.6%`)** | `-143,546 B`（免烧 `resources.bin`） | **`-1,802,058 B` (`-1.72 MiB` / `-46.6%`)** | `890` → **`0` (`-100%`)** | `29%` → **`61%`** |
| **397** (`metalio_eink4` · ESP32-S3 · `480×800 I1` SSD1677) | `3,351,088 B` (`3.20 MiB`) | **`1,849,456 B`** (`1.76 MiB`) | **`-1,501,632 B` (`-44.8%`)** | `-82,213 B`（免附 OTA resources 尾包） | **`-1,583,845 B` (`-1.51 MiB` / `-46.1%`)** | `933` → **`0` (`-100%`)** | `36%` → **`65%`** |
| **`generic_s3_spi_epd`** (ESP32-S3 · `480×800 I1` SSD1677 · 纯按键) | `3,233,552 B` (`3.08 MiB`) | **`1,826,464 B`** (`1.74 MiB`) | **`-1,407,088 B` (`-43.5%`)** | `-82,213 B`（免附 OTA resources 尾包） | **`-1,489,301 B` (`-1.42 MiB` / `-44.9%`)** | `930` → **`0` (`-100%`)** | `38%` → **`65%`** |

> **关键结论**：
> - 三个零 LVGL 极简目标均实现 **43.5%–44.8% 的 App Flash 缩减（1.34–1.58 MiB）** 与 **100% LVGL/esp_lv 符号清零（`0` 个符号）**，同时完整保留 `ibr_shell_create`、`ibr_local_provider_get`、`weread_provider_get`、`minimal_system_provider_get`、`bsp_display_get`、FreeType/ROM 字库与 Wi-Fi/HTTPS/SD 事务保护；
> - 既有 5 套 LVGL 阅读器目标（`470-reader`、`470-reader-single`、`397-reader`、`397-lite`、`generic_s3_spi_epd`）保持 `CONFIG_EINK_MINIMAL_UI=n` 默认构建，零行为回退。

---

## 5. 构建命令与验收状态

### 5.1 构建命令

```bash
# 激活 ESP-IDF v6.1 后，一键构建任意零 LVGL 极简目标：
python3 tools/firmware/build_board.py 470-minimal --build-dir /tmp/eink-470-minimal
python3 tools/firmware/build_board.py 397-minimal --build-dir /tmp/eink-397-minimal
python3 tools/firmware/build_board.py generic_s3_spi_epd-minimal --build-dir /tmp/eink-generic-minimal

# 主机纯 C11 (<512 B 栈帧) + ASan/UBSan 三硬件档案全量回归：
python3 tools/firmware/test_minimal_ui.py
```

### 5.2 验收矩阵

| 验收项 | 状态 | 说明 |
|---|---|---|
| `test_minimal_ui.py`（`-std=c11 -Wframe-larger-than=512` + ASan/UBSan，3 真实 BSP 档案） | **PASS** | `metalio-eink4-plus` (`684×1216 I4`)、`metalio-eink4` (`480×800 I1`)、`generic-s3-spi-epd` (`480×800 I1` 纯按键) 全部 0 泄漏 |
| `test_eink_pal_integration.py` / `test_weread.py` / `test_lifecycle_fixes.py` | **PASS** | 既有主机集成与生命周期回归全部通过 |
| `470-minimal` / `397-minimal` / `generic_s3_spi_epd-minimal` 洁净构建 + `esptool image-info` + `nm` | **PASS** | Checksum/Validation hash 有效，**0 `lv_*`/`esp_lv_*` 符号**，核心符号齐全 |
| `470-reader` (`verify_470.py`) / `470-reader-single` (`verify_single.py`) / `397-reader` / `generic_s3_spi_epd` | **PASS** | 既有 LVGL 阅读器零回归 |
| `check_dependencies.py`（跨 4 编译数据库全量检查） | **PASS** | 0 新例外、0/0 宏棘轮、0 `eink_bsp` 违规、7/7 Host 头通过、许可合规通过 |
| 470 / 397 / `generic_s3_spi_epd` 真机点亮、Wi-Fi 输密、传书、前光/VCOM、待机唤醒与 SD OTA | **`待实机验证`** | 尚未连接物理开发板烧录实测 |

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

---

## 3. 全新系统 UI 设计与实现（待专项讨论后动工）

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

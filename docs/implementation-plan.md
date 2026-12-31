# 五仓方案 B 第二轮复核与 `eink-firmware` 硬件 BSP 隔离总实现计划

> **生效日期**：2026-12-30  
> **覆盖范围**：统一统筹以下两条主线与后续演进，避免跨仓重构与板端隔离互相踩踏：
> 1. **Track A（Wave 1–4）**：五仓（`inkbook` / `libweread` / `ibreader` / `weread-app` / `eink-firmware`）**方案 B 第二轮复核** 6 项回归缺陷（`P0-1`、`P0-2`、`P1-1`、`P1-2`、`P1-3`、`P2-1`）与 **Provider ABI V2** 升级；
> 2. **Track B（Wave 5）**：`eink-firmware` 去 Metalio 硬件绑定 —— 按正式版 [eink-bsp-contract.md](eink-bsp-contract.md)（v1.0）完成 `components/eink_bsp/` 仓内硬隔离与 CI 边界门禁；
> 3. **Track C（Wave 6）**：按 [TODO.md](../TODO.md) §2 清理原厂 Metalio 历史包袱与 2026-12-30 开源许可/专有资产合规收口；
> 4. **Track D（Wave 7）**：按 [TODO.md](../TODO.md) §3 第二步与 §4 推进全新极简墨水屏系统 UI（待专项讨论）及按需拆出独立 `eink-bsp` 仓库。

---

## 1. 基线与总依赖拓扑

### 1.1 五仓基线

| 仓库 | 代码基线 | 最新复核文档提交 | 对应规范文档 | 核心职责 |
|---|---|---|---|---|
| **inkbook** | `1cce326` | `52b3f60` | [integration-weread.md](https://github.com/PseudoPower/inkbook/blob/main/docs/integration-weread.md) (§6.6) | 跨仓总览；验证 **P2-1**（独立 `.ikc` 不受损坏 `book.ikb` 影响） |
| **weread (`libweread`)** | `e9f6744` | `b852aa0` | [plan-b-acceptance.md](https://github.com/PseudoPower/libweread/blob/main/docs/plan-b-acceptance.md) | 主责 **P1-2**；配合 **P2-1**、**P0-2** |
| **ibreader** | `f6c91c5` | `368139a` | [architecture.md](https://github.com/PseudoPower/ibreader/blob/main/docs/architecture.md) (§7) | 主责 **P0-1**（宿主取消顺序）、**ABI V2**；配合 **P1-3** |
| **weread-app** | `ec06418` | `7d271e6` | [reader-integration.md](https://github.com/PseudoPower/weread-app/blob/main/docs/reader-integration.md) | 主责 **P0-1**、**P0-2**、**P1-1**、**P1-3**；配合 **P1-2**、**P2-1**、**ABI V2** |
| **eink-firmware** | `67c94f2` | `4cb08fa` | [weread-provider.md](weread-provider.md) / [eink-bsp-contract.md](eink-bsp-contract.md) / [TODO.md](../TODO.md) | Track A 静态集成与主机 PAL 故障注入；Track B `eink_bsp` 隔离；Track C 清理与许可收口；Track D 新 UI |

### 1.2 全局分波次拓扑（先稳阅读栈与 ABI，再切 BSP 与原厂包袱）

```mermaid
flowchart LR
    subgraph TrackA["Track A: 五仓方案 B 第二轮复核闭环"]
        W1A["Wave 1A: inkbook\n(P2-1 格式隔离用例)"]
        W1B["Wave 1B: libweread\n(P1-2 WRQ2 / P2-1 _ex / P0-2)"]
        W1C["Wave 1C: ibreader\n(ABI V2 / P0-1 / P1-3)"]
        W2["Wave 2: weread-app\n(bump 子模块 + 6 项回归 + ABI)"]
        W3["Wave 3: eink-firmware\n(bump 4 子模块 + PAL 注入 + 4 目标重编)"]
        W4["Wave 4: 五仓文档验收回填"]
        W1A --> W1B
        W1A --> W1C
        W1B --> W2
        W1C --> W2
        W2 --> W3
        W3 --> W4
    end

    subgraph TrackB["Track B: eink_bsp 仓内硬隔离"]
        W5A["Wave 5.1: 组件骨架 + C11 契约\n+ check_dependencies 门禁"]
        W5B["Wave 5.2: 两阶段 board.cmake\n+ Bus/SoC/Power 迁出"]
        W5C["Wave 5.3: Display/Input/\nFrontlight/Storage 迁出"]
        W5D["Wave 5.4: main 宏清零\n+ 首块非 Metalio 验证板"]
        W5A --> W5B --> W5C --> W5D
    end

    subgraph TrackCD["Track C & D: 清理、合规与新 UI"]
        W6["Wave 6: 原厂 Metalio 清理\n+ 2026-12-30 许可/资产收口"]
        W7["Wave 7: 全新极简墨水屏 UI\n+ 按需 subtree split eink-bsp"]
        W6 --> W7
    end

    W3 --> W5A
    W5D --> W6
```

**为什么必须按 Track A → Track B → Track C → Track D 推进**：
1. Track A 冻结 `Provider ABI V2` 与 6 项稳定性回归，确保 `external/{inkbook,ibreader,libweread,weread-app}` 在固件大动手术前已形成可信赖的回归基线；
2. Track B 在**保持 4 套固件持续可编**的前提下把硬件机制下沉到 `components/eink_bsp/`，让 `main/` 与 `Metalio` 硬件解耦并建立 `check_dependencies.py` 自动化边界防回退；
3. Track C 借助 Track B 隔离出的清晰边界安全裁撤原厂蜂窝/音频/助手/重资产与许可风险项（如 `EPDiy` LGPL-3.0 隔离或 `esp_lcd` 替换、`ft6336u_v04_app.bin`、`MiSans` 换 SIL OFL-1.1），避免清理与硬件驱混缠；
4. Track D 在干净的 `eink_bsp` + `ibreader` + `weread-app` 底座上落地全新极简墨水屏系统 UI（评估整机零 LVGL），并在满足多板卡/分权限条件后按需 `git subtree split` 独立建仓 `eink-bsp`。

> **不可逾越的架构红线**：
> - `libweread` 与 `ibreader` 互不依赖；`libweread` 默认（`WR_WITH_IKB=OFF`）独立构建零依赖 `inkbook`/`ibreader`；
> - `components/eink_bsp/` 零逆向依赖 `main/`、`lvgl`、`external/*`、`nvs*`、`esp_wifi*`、`esp_http*`、`esp_bt*` 及任何产品宏；
> - 全部底层 C11 核心（`inkbook`、`ibreader`、`libweread`、`weread-app`）维持 `-Wframe-larger-than=512` 栈帧上限。

---

## 2. 关键技术决策（已对齐规范）

| 编号 | 决策主题 | 正式方案 | 依据 |
|---|---|---|---|
| **D-R2-1** | Provider ABI V2 | 保留 `IBR_PROVIDER_API_V1 = 1u`，新增 **`IBR_PROVIDER_API_V2 = 2u`**；`ibr_provider_t` 冻结 V1 前缀偏移，末尾追加 `struct_size` 与 `prepare_shutdown`；`ibr_host_t` 带 `api_version` + `struct_size` 且 `notify_chapter_ready*` 返回 `ikb_err_t`。**V2 宿主在 `init` 前明确拒绝所有 V1 插件**（含 `5b51227` 64 B 与 `f6c91c5` 72 B） | 两种历史 V1 布局同标 V1 无法凭版本号区分，fail-closed 拒绝可杜绝 ASan 越界读；旧宿主凭 V1 前缀检查安全在 `init` 前拒绝 V2 插件 |
| **D-R2-2** | WRQ2 线格式（P1-2） | `wr_sync_record_t` 新增 `local_unresolved`、`cloud_target_pending`、`cloud_target_unit`（默认全 0 兼容存量调用方）。已解析记录继续写 92 B **`WRQ1`**；仅含未换算云端目标时写 96 B **`WRQ2`**（`0x32515257`）；读端双兼容 | 不破坏任何既有 `WRQ1` 92 B 黄金用例与存量设备；显式记录单位与未换算态，杜绝纯 ASCII 600 与未换算 600 混淆 |
| **D-R2-3** | 异书冲突交互（P1-1） | 阅读乙书期间甲书冲突到达时**延迟提示**（不弹窗、不关闭乙书），甲书 `.wrq` 保持 `pending=true, blocked=true` 且自动 POST=0，按 `(account_vid, book_id, version)` 缓存延迟冲突并在回到甲书或触发同步时弹出解决 | 保护乙书实例、页、锚点与已保存进度零抖动；账号或版本变更后旧冲突自动失效 |
| **D-R2-4** | 整书损坏批量查询（P2-1） | 原 `wr_ikb_resolve_chapters_batch[_io]` 保持严格整批失败语义不变；新增 **`wr_ikb_resolve_chapters_batch_ex`**（带 `wr_ikb_batch_report_t`），整书损坏时撤销未校验整书切片并仅发布独立校验的 `.ikc` 结果 | 单遍完成扫描、零逐 UID 重开损坏整书、保留原接口事务契约且不向应用暴露目录规则 |
| **D-BSP-1** | `eink_bsp` 宿主可测与总线锁序 | 以 `bsp_types.h` 定义平台中立 `bsp_err_t`（Host 无 IDF 可编译）；以 `bsp_bus_quiesce_for_flash(bool)` 供 `main/` `FlashAccessGuard` 维持 `Flash -> I2C -> NVS` 锁序；`board.cmake` 支持 ESP-IDF `CMAKE_BUILD_EARLY_EXPANSION` 两阶段展开 | 彻底解决草案中 `<esp_err.h>` 绑定、Flash/I2C 并发冲突与 IDF 两阶段组件扫描依赖缺失三大隐患 |

---

## 3. Track A：五仓方案 B 第二轮复核实现计划（Wave 1–4）

### Wave 1A：`inkbook`（P2-1 格式层验证）
- 不改 `.ikc`/`.ikb` 二进制格式。
- 在 `tests/test_format.c` 新增 `test_standalone_ikc_unaffected_by_corrupt_ikb`：保留合法独立 `101.ikc`，对 `book.ikb` 分别破坏文件头、破坏索引 CRC、注入中途读错；断言 `book.ikb` 沿用 §6.5 返回值且不发布未校验切片，而 `101.ikc` 的打开与读取结果完全不变。

### Wave 1B：`weread` / `libweread`（P1-2 主责、P2-1、P0-2）
1. **P1-2（`weread_sync.h`、`src/storage/wr_sync.c`）**：
   - 新增 `WR_WRQ2_MAGIC`、`wr_sync_offset_unit_t`、`local_unresolved`、`cloud_target_pending`、`cloud_target_unit` 及辅助判断函数 `wr_sync_record_has_local_position` / `wr_sync_record_has_pending_cloud_target`；
   - `wr_sync_load_position` 仅在 `!rec->local_unresolved` 时允许 `.wrq` 参与 `.wrp` 断电恢复；未换算云端目标（如 UTF-16 `600`）绝不填入 `local.offset` 或覆盖有效 `.wrp`；
   - `wr_sync_adopt_cloud` 遇到磁盘已有 `pending == true` 时拒绝覆盖并返回 `WR_ERR_ABORTED`（未获用户确认保留本地待提交记录）；`wr_sync_resolve_use_cloud` 允许清除 `pending`/`blocked`，但在 `cloud_local_pos == NULL` 时同样只写 `WRQ2` 不写 `.wrp`；
   - `wr_sync_queue_local` 保留已确认/冻结的云端 `base` 同时清除 `local_unresolved` 与 `cloud_target_pending`；
   - 在 `tests/test_sync.c`（默认 `WR_WITH_IKB=OFF`）覆盖无旧位置、已有有效 `.wrp`、已有待提交记录三种场景的重启恢复与回归；在 `tests/test_ikc.c`（`WR_WITH_IKB=ON`）覆盖中文（UTF-16 600 → UTF-8 1187）、ASCII、代理对换算与暂态失败重试。
2. **P2-1（`weread_ikb.h`、`src/ikc/wr_ikc.c`）**：
   - 保留 `wr_ikb_resolve_chapters_batch[_io]` 严格整批失败语义；
   - 新增 `wr_ikb_resolve_chapters_batch_ex(..., wr_ikb_batch_report_t *out_report)`：Step 1 独立校验 `<uid>[t].ikc`，Step 2 仅打开扫描 `book.ikb` 一次；若整书头/CRC/IO 失败，立即关闭句柄、撤销全部暂定整书切片，仅发布已独立校验的 `.ikc`（101 就绪、103 缺图、107 损坏），将其余条目置 `WR_IKC_MISSING` + `book_ikb_err`；
   - 在 `tests/test_ikc.c` 补全原接口与 `_ex` 对比、原子替换完好整书恢复 104、千章 1 次打开 / 1 次扫描 / 125 次索引读取校验。
3. **P0-2（`weread.h`、`tests/test_core.c`）**：
   - 保持 `wr_shelf_fetch_books` 签名不变并明确文档注释；在默认独立构建测试中覆盖 HTTP 200 空数组、缺项、重复顶替、等量错误 ID、乱序完整响应、非法 JSON 与回调中止。

### Wave 1C：`ibreader`（ABI V2、P0-1、P1-3）
1. **ABI V2（`ibr_provider.h`、`ibr_plugin_posix.c`、`ibr_shell.c`）**：
   - 定义 `IBR_PROVIDER_API_V2 = 2u`（保留 `V1 = 1u` 与 V1 前缀偏移），扩展 `ibr_provider_t`（`struct_size`、`prepare_shutdown`）与 `ibr_host_t`（`api_version`、`struct_size`、`notify_chapter_ready*` 返回 `ikb_err_t`）；
   - `ibr_plugin_load` 与 `ibr_shell_add_provider` 共用同一 ABI 校验函数，在 `init` 前拒绝所有 V1 与尺寸不符的 Provider，失败不残留句柄或注册项，不影响 `local_provider`。
2. **P0-1 宿主取消顺序（`ibr_shell.c`）**：
   - `ibr_shell_destroy`：先对全部挂载 Provider 调用 `prepare_shutdown`（零等待前取消传输、停止接收新工作，保持内容源存活）→ `shell_close_active_reader` → `shell_quiesce_all_tasks` → 逐个 `shutdown` → 释放壳层资源；
   - `ibr_shell_remove_provider`：先仅对目标 Provider 调用 `prepare_shutdown`（不干扰其他 Provider）→ 若当前在读该源则 `shell_close_active_reader` → `shell_quiesce_all_tasks` → `shutdown` → 移除槽位。
3. **P1-3 重载结果确认（`ibr_shell.c`）**：
   - `handle_chapter_notification` 返回 `ikb_err_t`：过期/挂起返回 `IKB_ERR_ABORTED`；当前章重载后若仍处于 `cur.missing` 恢复原锚点并返回 `IKB_ERR_NOT_FOUND`；重载失败恢复原锚点与原可读页并返回底层错误；仅真正加载出可读章节并定位到目标锚点时递增 `chapter_reloads_ok` 并返回 `IKB_OK`。
4. **同步升级与测试**：
   - 更新 `ibr_local_provider.c`、`tests/mock_plugin.c` 与 `tests/test_pal_ui_shell.c`；
   - 补齐 P0-1（含可取消与忽略取消两种后端、已挂起销毁/直接销毁/直接移除三路径、两套屏幕配置）与 P1-3 重载故障重试用例；
   - 新增独立产物 4 组合 ABI 矩阵验证脚本（用 `git archive` 分别独立编译 `5b51227`、`f6c91c5` 与 V2 产物，在 ASan/UBSan 下跑通全部组合并记录结果）。

### Wave 2：`weread-app`（子模块升级 + 6 项回归 + ABI V2）
升级 `external/ibreader` 与 `external/libweread` 后修改 `src/weread_provider.c`、`src/plugin_entry.c` 与 `tests/test_weread_provider.c`：
- **ABI V2**：导出 `IBR_PROVIDER_API_V2` + `struct_size` + `wra_prepare_shutdown`；`wra_init` 复制 `*host` 前校验 `api_version >= V2 && struct_size >= sizeof(ibr_host_t)`。
- **P0-1**：实现 `wra_prepare_shutdown`（置 `shutting_down/suspended`、递增 `online_epoch`/`suspend_epoch`、取消 HTTP 传输、保持 `active_doc/client` 至 `wra_shutdown`）；`doc_on_close` 退出期间禁派 `WRA_JOB_PUSH_SYNC`；`wra_init` 复位传输取消标志保证重登仅 1 条轮询链。
- **P0-2**：`worker_run_shelf_sync` 逐批用位图核对响应 ID 集合覆盖全部请求 ID（兼容乱序、去重上游重复 ID、拒绝空数组/缺项/重复顶替/等量错 ID），全部批次校验通过后才原子写 `meta.json` / `shelf.jsonl` 与预热封面；合法空 `bookIds:[]` 允许发布空书架。
- **P1-1**：分离冲突目标与返回上下文并增加延迟冲突槽；阅读乙书时收到甲书冲突不切换屏幕、不关闭乙书；`handle_conflict_action` 校验 `account_vid` 与 `book.version`（切账号或版本旧操作失效）；回到甲书或触发同步时正常弹出解决。
- **P1-2**：`open_shelf_book_ex` 优先检查 `.wrq` 的 `wr_sync_record_has_pending_cloud_target`：若章节已落盘则当场换算并原子落盘 UTF-8 字节位置（如 1187）与基线 600（`pending=false, blocked=false`）；未就绪则挂起 `pending_restore_*`（同时填好 `pending_cloud_prog`）等待展开或重试。
- **P1-3**：`wra_notify_active_chapter_ready` 绝不在换算前清空 `pending_restore`；依次执行「换算 → 持久化 → 宿主 `notify_chapter_ready_at` 返回 `IKB_OK`」，任一步暂态失败均保留 `pending_restore`、不退回偏移 0、不循环下载或重载；`WRA_ACT_RETRY_RELOAD` 二次核对实例与用户导航后单次重试恢复原锚点。
- **P2-1**：`refresh_catalog_badges` 切用 `wr_ikb_resolve_chapters_batch_ex`，7 章混合样本破坏 `book.ikb` 头时 101 `"已就绪"`、103 `"缺图"` 均可读（`就绪 2/7`），104/107 标 `"损坏"` 不计就绪；替换完好整书后恢复 `3/7`，千章指标不变。
- **验收**：静态入口与动态 `dlopen` 入口全部新旧用例各连跑 **3 轮**（普通 512 B 栈帧检查 + ASan/UBSan），并运行新旧宿主×新旧插件 4 组合真实产物矩阵。

### Wave 3–4：`eink-firmware` 静态集成验证与五仓文档回填
1. 更新四个子模块 `external/{inkbook,ibreader,libweread,weread-app}`；核对 [weread_screen.cc](../main/ui/apps/weread/weread_screen.cc) 保持 `DestroyRuntime` 先取消传输再销毁与 `TryResumeShellFromStandby` 挂载保护，且零新增板端在线业务。
2. 扩展 [test_eink_pal_integration.cc](../tools/firmware/test_eink_pal_integration.cc)：为 `SdAccessTransaction` 模拟钩子加入按序号注入单次存储拒绝，补齐 **Test 5A–5F（对应 P0-1/P0-2/P1-1/P1-2/P1-3/P2-1）+ 静态 ABI 检查**（覆盖 S31 `684×1216 I4` 与 S3 `480×800 I1` 双屏）。
3. 依次运行：
   - `python3 tools/checks/check_dependencies.py`
   - `python3 tools/firmware/test_eink_pal_integration.py`
   - `python3 tools/firmware/test_weread.py` & `python3 tools/tests/test_lifecycle_fixes.py`
   - 空构建目录通过 [build_board.py](../tools/firmware/build_board.py) 重编 `470`、`470-reader`、`470-reader-single`、`397-reader`（复查 `CONFIG_WR_WITH_IKB=y`、镜像校验与分区余量）。
4. Wave 4 回填五仓文档勾选状态、提交号、测试指标与 ABI 矩阵结果；470 / 397 实机行按实测情况填写，未测项严格保持 **`待实机验证`**。

---

## 4. Track B：`components/eink_bsp/` 硬件 BSP 仓内硬隔离（Wave 5）

严格按正式版 [eink-bsp-contract.md](eink-bsp-contract.md)（v1.0）执行，分 4 个零破坏子波次推进，每个子波次结束时 4 套既有固件均可完整编译且 `check_dependencies.py` 全绿。

### Wave 5.1：组件骨架、7 个纯 C11 契约头与 CI 边界门禁
- 创建 `components/eink_bsp/` 目录骨架、`Kconfig`、支持 `CMAKE_BUILD_EARLY_EXPANSION` 两阶段展开的 `CMakeLists.txt`，以及正式版定义的 7 个头文件：`include/{bsp_types.h,bsp_profile.h,bsp_display.h,bsp_input.h,bsp_power.h,bsp_frontlight.h,bsp_storage.h}`。
- 扩展 [check_dependencies.py](../tools/checks/check_dependencies.py)：
  1. 扫描 `components/eink_bsp/`，对 `main/*`、`lvgl*`、`external/*`、`nvs*`、`esp_wifi*`、`esp_http*`、`esp_bt*` 及产品宏执行 0 白名单拦截；
  2. 为 `main/` 中存量 `CONFIG_BOARD_TYPE_*` / `CONFIG_DISPLAY_BACKEND_*` 建立上限基线，禁止新增；
  3. 增加 Host 无 ESP-IDF 环境的纯 C11（`-std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion`）与 C++20 头文件语法门禁。
- 将阅读字号、页边距、默认语言、AP SSID、USB 厂商名、超时策略等产品级默认值从 `main/boards/*/config.h` 抽离回 `main/`（如 `main/sysmgmt/product_defaults.h`）。

### Wave 5.2：构建去二元分支 + Bus / SoC / Power 下沉
- 建立 `components/eink_bsp/boards/{metalio_eink4,metalio_eink4_plus,metalio_eink4_lite}/`（各自独立 `board.cmake` + `board_profile.c` + `sdkconfig.defaults`），消除 `main/CMakeLists.txt` 的 `if(_board_ssd1677) ... else() ...` 二元分支，同步更新 [build_board.py](../tools/firmware/build_board.py) 支持按板目录自动发现与透传 `-DBSP_BOARD`。
- 迁出 `shared_i2c_bus`、`peripheral_i2c_bus`、`i2c_critical.lf` 到 `components/eink_bsp/drivers/bus/`，实现 `bsp_bus_quiesce_for_flash()` 并接入 `main/` `FlashAccessGuard`（维持 `Flash -> I2C -> NVS` 锁序）。
- 迁出 `s31_sleep_sdk.cmake` 到 `components/eink_bsp/soc/esp32s31/`；剥离 `power_hw` 中功放/蜂窝/蓝牙/网络业务回调后迁入 `components/eink_bsp/drivers/power/`，实现 `bsp_power_ops_t`（含 `sleep_cancelled`、`prepare_power_off`、`power_off` 与 SoC 唤醒能力宏兼容）。
- `BOARD_COMMON_SRCS` 瘦身：Metalio 专属芯片（`cx25601n`、`bq27220_soc`、`pcf8563`、`sc7a20h`、`tca9555/pca9555`）仅在对应板卡 `board.cmake` 引入，未选中驱动零编译。

### Wave 5.3：Display / Input / Frontlight / Storage 四大子系统下沉
- **Display**：将 `ssd1677` 与 `epdiy`（标注 `LGPL-3.0` 按需编译）包装为 `bsp_display_ops_t`，统一 `BSP_PIXFMT_I1/I4/L8` 极性、默认竖屏坐标系与 `BSP_REFRESH_FULL` 黑平衡；刷新策略、VCOM NVS 持久化与 `ibreader` PAL 适配留在 `main/`；[weread_screen.cc](../main/ui/apps/weread/weread_screen.cc) 彻底改用 `bsp_display_caps_t` 查询，删除全部 `#if CONFIG_DISPLAY_BACKEND_SSD1677`。
- **Input**：将 GPIO/IO 扩展器按键、`cst816s`/`ft6336u` 触控与盖板虚拟键坐标映射下沉为 `bsp_input_ops_t`（输出 `BSP_KEY_COVER_*` 且不泄漏越界 `TOUCH`）；手势与 BLE 翻页器留在 `main/`。
- **Frontlight & Storage**：将纯硬件前光 PWM 输出迁为 `bsp_frontlight_ops_t`（渐变与 NVS 留 `main/`）；将 SDMMC/SDSPI 挂载/停放与 TinyUSB MSC 块设备切换迁为 `bsp_storage_ops_t`（`SdAccessTransaction` 与 `--wrap=f_open...` 留 `main/`，与 `ibr_pal_fs_esp32.cc` 对齐）。

### Wave 5.4：`main/` 宏清零 + 第一块非 Metalio 验证板
- 清理 `settings_screen.cc`、`book_settings_sheet.cc`、`epd_reader_aa.cc`、`wallpaper_frame.cc`、`user_config.cc` 等处全部 `#if CONFIG_BOARD_TYPE_*` / `#if CONFIG_DISPLAY_BACKEND_*`，使 `check_dependencies.py` 的板型/屏控宏白名单归零；缩减 [dependency_boundaries.json](../tools/checks/dependency_boundaries.json) 中的 15 条 `board_assembly` 历史例外。
- 接入一块常见非 Metalio ESP32-S3 SPI 墨水屏验证板（如 Waveshare 3.97 / X4 Pro / Seeed Sticky），验证**仅增 `components/eink_bsp/boards/<new-board>/`、零改 `main/`** 即可完整编译并在真机点亮。

---

## 5. Track C：原厂 Metalio 包袱清理与许可合规收口（Wave 6）

在 Track A 实机验证闭环且 Track B 硬件边界固化后，按 [TODO.md](../TODO.md) §2 执行纯净阅读器瘦身与许可审计闭环：

1. **原厂业务与冗余模块裁撤**：
   - 确认 S31/S3 `ibreader` + `weread-app` 实机验收通过后，退役旧 `main/business/{weread,reader}/`、`main/ui/apps/{weread（旧残留）,book}/` 重复排版管线；
   - 移除云端绑定与对话助手（`yunxin_binding`、`cloudzao_endpoints`、`device_config_client`、`conversation`、`assistant`、`workbuddy`、`mcp_tool`、`infra/protocols`、`a2ui`）；
   - 移除蜂窝/电话/短信与音频/蓝牙子系统（`telephony`、`sms`、`nt26_board`、`uart_eth_modem`、`audio`、`audiobook`、`bluetooth`）及原厂冗余应用（`app_store`、`checklist`、`weather`、未使用图标与音频资产）；
   - 收敛 `CMakeLists.txt` 与 `build_board.py` 为纯净阅读器固件，清理 `esp-opus`、`minimp3`、`esp-ml307` 等无用组件，退役原厂重型 `Board` 基类。
2. **2026-12-30 许可与专有资产审计收口**：
   - **470 并行屏驱动 `EPDiy`（`LGPL-3.0`）**：按分发策略落实二选一——方案 A 基于 ESP-IDF `esp_lcd`（Apache-2.0）重写并替换非 Apache 波形；或方案 B 按 LGPL-3.0 开源改动、关闭跨边界 LTO 并提供可重链接 `.a` 与协议全文；
   - **触控专有二进制**：默认设置 `BOARD_TOUCH_UPGRADE_ON_BOOT=0` 并移除仓内 `ft6336u_v04_app.bin`（或对外分发前补齐供应链书面授权）；
   - **字体替换**：用 **SIL OFL-1.1** 字体（思源黑体 / Noto Sans SC、霞鹜臻楷、遍黑体等）重建默认 `font.fontpack` 并删除仓内 `tools/ttf-fonts/MiSans/` 源 `.ttf`；
   - **词库与品牌清理**：评估清理 `CC BY-SA 4.0` 拼音词库与 `tools/firmware-pocket-skill/`；清除全部 `Metalio`、`墨塔`、`CloudZao`、`WorkBuddy`、`百问` 商标文案、USB 描述符与原厂壁纸；
   - **第三方许可清单**：生成根目录 `THIRD_PARTY_LICENSES` 并在系统「关于」页展示（覆盖 Apache-2.0 `NOTICE`、MIT/zlib/libpng、FreeType 选择 `FTL`、`esp_new_jpeg` 乐鑫芯片限定说明，以及确认关闭 LVGL `frogfs`/`vg_lite`）。

---

## 6. Track D：全新极简墨水屏系统 UI 与按需拆仓（Wave 7）

1. **全新极简系统 UI（待专项设计评审后动工，见 [TODO.md](../TODO.md) §4）**：
   - 统一纯墨水屏排版语言（高对比线框、按 `bsp_panel_geometry_t` 与 `I1/I4` 自适应栅格、离散翻页）；
   - 评估桌面、设置、Wi-Fi 轻量键盘、传书中心（USB MSC + 局域网传书）、前光/VCOM 设置、单槽 `10 MiB` `user_font` 字库管理与本地 SD 升级全部脱离 LVGL，直接构建在 `ibreader` 微 UI 画布上，实现整机 **零 LVGL 依赖**。
2. **按需拆出独立 `eink-bsp` 仓库（见 [TODO.md](../TODO.md) §3 第二步）**：
   - 当稳定适配 ≥ 3 块不同厂商板卡、需要开源/闭源分权限维护、或复用支撑第二个产品固件时，执行 `git subtree split -P components/eink_bsp` 建仓并通过 `idf_component.yml` / submodule 接入，业务层代码零改动。

---

## 7. 全阶段交付验收矩阵

| 阶段 | 核心门禁命令 / 检查项 | 通过标准 |
|---|---|---|
| **Wave 1A–1C** | `inkbook` / `libweread`（`WR_WITH_IKB=OFF` 与 `ON`）/ `ibreader` 空目录 CMake + `ctest`（普通 512 B 栈帧检查 + Sanitizer 切换）+ `ibreader` 独立产物 ABI 4 组合矩阵 | 全部单元测试绿灯；`libweread` 独立构建零依赖；ABI 4 组合在 ASan/UBSan 下无越界、无句柄泄漏 |
| **Wave 2** | `weread-app` 空目录构 `test_weread_provider` + 全目标（普通 + ASan/UBSan）；静态 + 动态 `dlopen` 回归连跑 3 轮 + 4 组合 ABI 矩阵 | 6 项回归双入口 3 轮全过；零泄漏、零回调残留；`-Wframe-larger-than=512` 零告警 |
| **Wave 3–4** | `check_dependencies.py`、`test_eink_pal_integration.py`（Test 1–5F）、`test_weread.py`、`test_lifecycle_fixes.py`；`build_board.py` 重编 `470`、`470-reader`、`470-reader-single`、`397-reader` | 全部主机注入与静态构建 PASS；三套阅读器启用 `CONFIG_WR_WITH_IKB=y`；实机表未跑项保持 `待实机验证` |
| **Wave 5** | 扩展版 `check_dependencies.py` + Host C11/C++20 头文件门禁 + 既有 4 目标 + 1 块非 Metalio 验证板构建 | `components/eink_bsp/` 0 违规；`main/` 板型/屏控宏清零；验证板零改 `main/` 编译通过 |
| **Wave 6–7** | 全仓关键字/许可/二进制扫描 + 纯净阅读器镜像体积与内存水位复核 + 实机测试矩阵 | 零残留原厂商标与未授权专有资产；`THIRD_PARTY_LICENSES` 完整；实机压测与 UI 走查通过 |

---

## 8. 执行收口总表（2026-12-31）

> **口径说明**：本表严格区分 **已完成的主机测试 / 静态集成 / ESP-IDF v6.1 洁净构建 / CI 门禁证据** 与 **未连接物理硬件的 `待实机验证` 项**。所有四条主线（Track A–D）的软件架构重构、合规清理、零 LVGL 极简 UI、独立 `eink-bsp` 拆仓就绪与自动化门禁均已收口通过；物理板卡实机回归统一保持 **`待实机验证`**。

### 8.1 全轨波次交付总览

| 轨道 / 波次 | 涉及仓库与提交 | 核心交付内容 | 主机 / 构建 / 门禁验收结果 | 实机状态 |
|---|---|---|---|---|
| **Track A · Wave 1A** | `inkbook@f7d9246` | P2-1 格式隔离用例（独立 `.ikc` 不受损坏 `book.ikb` 头/CRC/读错影响） | **PASS**（空目录 CMake + `ctest`） | 无硬件依赖 |
| **Track A · Wave 1B** | `libweread@e5a36f6` | P1-2 `WRQ2` 未换算云端目标持久化、P2-1 `wr_ikb_resolve_chapters_batch_ex`、P0-2 书架完整性校验 | **PASS**（`WR_WITH_IKB=OFF` 零依赖独立构建与 `ON` 构建全绿） | 无硬件依赖 |
| **Track A · Wave 1C** | `ibreader@30f5b51` | Provider **ABI V2**（`api_version=2`, `struct_size`, `prepare_shutdown`）、P0-1 宿主取消顺序、P1-3 重载结果回报 | **PASS**（含 `5b51227`/`f6c91c5`/V2 四组合真实产物 ABI 矩阵 ASan+UBSan 全过） | 无硬件依赖 |
| **Track A · Wave 2** | `weread-app@9640299` | 升级子模块 + 6 项第二轮回归（P0-1/P0-2/P1-1/P1-2/P1-3/P2-1）+ ABI V2 | **PASS**（静态 + `dlopen` 双入口连跑 3 轮 ASan+UBSan，`<512 B` 栈帧 0 告警） | 无硬件依赖 |
| **Track A · Wave 3–4** | `eink-firmware@891ca7c`、`4078ba5` | 升级 4 子模块 + `test_eink_pal_integration.cc` Static ABI V2 & Test 5A–5F 故障注入 + 4 目标重编 + 五仓验收回填 | **PASS**（主机 Test 1–5F + 4 目标洁净构建全绿） | **`待实机验证`**（470 / 397） |
| **Track B · Wave 5.1** | `eink-firmware@97b9d75` | `components/eink_bsp/` 骨架、7 个纯 C11 契约头、产品默认值剥离、`check_dependencies.py` 隔离与 Host 头门禁 | **PASS**（`eink_bsp` 0 违规、7/7 Host C11+C++20 头通过） | **`待实机验证`** |
| **Track B · Wave 5.2** | `eink-firmware@0aee102` | 两阶段 `board.cmake` 自动发现、`bsp_bus_quiesce_for_flash`、`soc/esp32s31` 与电源驱动下沉 | **PASS**（全目标洁净构建 + 边界门禁全绿） | **`待实机验证`** |
| **Track B · Wave 5.3** | `eink-firmware@6a3b1c6` | Display（`ssd1677`/`epdiy`）、Input/Touch、Frontlight、Storage 四大子系统下沉 | **PASS**（全目标洁净构建 + 边界门禁全绿） | **`待实机验证`** |
| **Track B · Wave 5.4** | `eink-firmware@57a71f7` | `main/` 板型/屏控宏清零（`board_macro_ratchet: 0/0`）+ 首块非 Metalio 验证板 `generic_s3_spi_epd` | **PASS**（6 目标洁净构建、零改 `main/` 验证通过） | **`待实机验证`**（470 / 397 / `generic_s3_spi_epd`） |
| **Track C · Wave 6.1** | `eink-firmware@59f48c2` | 裁撤原厂蜂窝/音频/蓝牙/助手/WorkBuddy/MCP/小游戏/冗余应用与组件，统一纯净 Wi-Fi 墨水屏阅读器 | **PASS**（`verify_470.py` 0 原厂膨胀符号残留） | **`待实机验证`** |
| **Track C · Wave 6.2** | `eink-firmware@a1f0f8a` | 2026-12-30 许可合规收口：`EPDiy` LGPL-3.0 方案 B 非 LTO 隔离、删除 `ft6336u_v04_app.bin`、OFL-1.1 替换 `MiSans`、清理 `CC BY-SA` 词库与品牌标识、落地 `THIRD_PARTY_LICENSES.md` / `LICENSES/` 与 CI 门禁 | **PASS**（0 专有二进制、0 MiSans、4 份许可文档与 `LV_USE_FS_FROGFS/VG_LITE=n` 均过门禁） | **`待实机验证`** |
| **Track D · Wave 7.1** | `eink-firmware@2c30735` | 零 LVGL 极简墨水屏系统 UI（[minimal-ui-design.md](minimal-ui-design.md)）：纯 C11 `<512 B` `minimal_system_provider`（ABI V2）、`minimal_font_pal`、`minimal_shell_app` 与 `*-minimal` 构建配置 | **PASS**（App Flash 缩减 **43.5%–44.8%**，**0 个 `lv_*`/`esp_lv_*` 符号**，`test_minimal_ui.py` 3 档案 0 泄漏） | **`待实机验证`**（470 / 397 / `generic_s3_spi_epd`） |
| **Track D · Wave 7.2** | `eink-firmware`（Wave 7.2 收口批） | `components/eink_bsp/` 独立建仓包（`idf_component.yml` v1.0.0、`README.md`、`LICENSE`、`test_host/run_host_tests.sh`）+ 一键拆仓验证脚本 [`split_eink_bsp.sh`](../tools/firmware/split_eink_bsp.sh) + 全量离线构建与文档收口 | **PASS**（4 板 Host 契约测试、worktree & subtree split dry-run、离线 IDF v6.1 四目标构建、5 项 `check_dependencies.py` 门禁与 4 套主机回归全绿） | 无新增硬件依赖（物理板卡项保持 **`待实机验证`**） |

### 8.2 Wave 7.2 最终自动化验收基线

| 门禁 / 验证命令 | 结果 | 关键实测指标 |
|---|---|---|
| `bash components/eink_bsp/test_host/run_host_tests.sh` | **PASS** | `7/7` 公开头纯 Host C11 + C++20（`-U ESP_PLATFORM`）通过；`-O2 -Wframe-larger-than=512` 与 ASan+UBSan 全 4 板卡档案（`metalio-eink4-plus` / `metalio-eink4` / `metalio-eink4-lite` / `generic-s3-spi-epd`）通过 |
| `bash tools/firmware/split_eink_bsp.sh --verify-worktree` & `--dry-run` | **PASS** | 独立目录完整性（7 公开头、4 `board.cmake`、打包文件）、0 禁用引用扫描（148 源码/头 + 13 构建/清单）、独立树内 Host 测试全部通过；0 临时分支残留 |
| `470-reader` + `verify_470.py`（ESP-IDF v6.1 空目录） | **PASS** | `3,720,976 B` App（5 MiB 槽余 `1,521,904 B`），6 分区镜像、SHA256、符号表与 `verify_470.py` 全过 |
| `470-minimal` + `esptool --chip esp32s31 image-info` | **PASS** | **`2,062,464 B`** App（5 MiB 槽余 `61%`，较 `470-reader` 省 **44.6%**），Checksum & Validation hash valid，**`0` 个 LVGL 符号** |
| `397-reader` + `esptool --chip esp32s3 image-info` | **PASS** | `3,433,301 B` OTA（App `0x332230`，5 MiB 槽余 `36%`），Checksum & Validation hash valid |
| `generic_s3_spi_epd-minimal` + `esptool --chip esp32s3 image-info` | **PASS** | **`1,826,464 B`** App（5 MiB 槽余 `65%`，较同板 LVGL 省 **43.5%**），Checksum & Validation hash valid，**`0` 个 LVGL 符号** |
| `check_dependencies.py`（跨 `470-reader` / `397-reader` / `470-minimal` 3 编译库） | **PASS** | 5 项全过：依赖边界（607 文件、34 既有装配例外）、`eink_bsp` 隔离（148 源码/头 + 7 CMake/Kconfig，**0 例外**）、宏棘轮（**`0/0`**）、Host 头（**`7/7`**）、许可/资产合规（0 专有二进制、0 MiSans、4 文档） |
| 全部 4 套主机回归（`test_minimal_ui.py` / `test_eink_pal_integration.py` / `test_weread.py` / `test_lifecycle_fixes.py`） | **PASS** | 3 档案零 LVGL 回归、Test 1–5F PAL 故障注入、13 项 `libweread` 回归、`render_lcd` 生命周期注入全部通过 |

### 8.3 待执行物理硬件项清单（全部标记 `待实机验证`）

1. **470（ESP32-S31）与 397（ESP32-S3）`*-reader` 实机回归（`待实机验证`）**：真机验证微信读书扫码/取消/重登、两批书架同步、慢网翻页与同书跨章晚到通知、落盘未消费即休眠/卸载/失败挂载/重挂唤醒，以及方案 B 第二轮 P0-1/P0-2/P1-1/P1-2/P1-3/P2-1 实机验收（详见 [weread-provider.md](weread-provider.md)）。
2. **470 / 397 / `generic_s3_spi_epd` 零 LVGL `*-minimal` 实机点亮与交互打磨（`待实机验证`）**：真机验证黑白线框观感、刷新残影与留白、离散分页 ASCII 键盘 Wi-Fi 配网、USB MSC / 局域网 Wi-Fi 传书、前光/VCOM 调节、10 MiB `user_font` ROM 烧录、待机唤醒与本地 SD OTA。
3. **`generic_s3_spi_epd` 非 Metalio 验证板实机点亮（`待实机验证`）**：在物理 ESP32-S3 + 3.97" SSD1677 + 1-bit SDMMC + 5 按键开发板上确认纯硬件 `eink_bsp` 驱动点亮与交互无误。
4. **后续按需项（依赖上述实机验收或业务触发）**：
   - 470/397 实机通过 `ibreader` + `weread-app` 验收后，删除旧 `main/business/{weread,reader}/` 与 `main/ui/apps/{weread,book}/` 重复管线；
   - 按 [TODO.md](../TODO.md) §3 第二步触发条件，执行 `tools/firmware/split_eink_bsp.sh --branch eink-bsp-split` 推向独立 `eink-bsp` 仓库；
   - *（可选未来硬件工作，`待实机验证`）* 若需脱离 `EPDiy` LGPL-3.0 方案 B，可基于 ESP-IDF `esp_lcd`（Apache-2.0）重写 470 并行屏驱动。

# 微信读书 Provider 迁移与固件验收

复核基线为 `eink-firmware@b27cb47`（旧子模块：`weread-app@7d57037`、`ibreader@1c993d8`、`libweread@e88e303`、`inkbook@2ded3d6`）。当前已完成通用 Provider 迁移与主机/全目标构建验收，使用子模块版本：

- `external/inkbook`：`1cce326` (`1cce3269dcadab56ccd427cdba62a4f8b2f3d454`)
- `external/ibreader`：`f6c91c5` (`f6c91c58b224cbbc469e57abf29472e988666ddb`)
- `external/libweread`：`e9f6744` (`e9f6744284835fe2fa02454df2ba53c27af34e06`)
- `external/weread-app`：`ec06418` (`ec06418` — 含 `wra_init` 零嵌套 `storage_begin` 修正)

整机实机结论单独记录，未执行硬件测试的设备统一标记为 **待实机验证**。

## P0 将在线业务交还通用 Provider

[固件阅读界面](../main/ui/apps/weread/weread_screen.cc) 已移除全部板端在线业务装饰器（删除 `Esp32WeReadProviderCtx`、`RunOnlineQrLogin`、`SyncOnlineShelfAndCovers`、`Esp32WraOnAction`、`kEsp32WeReadProvider` 等，代码行数由 1,744 行精简至 918 行），仅保留 BSP/HAL/PAL 接线并直接挂载 `weread_provider_get()`，通过 `weread_provider_set_http_backend`（`Esp32HttpTransport`）与 `weread_provider_set_platform_hooks`（`SdAccessTransaction`）注入传输与存储事务边界，并挂载 NVS 持久化 `wr_client_t`。

| 归属 | 迁移后的职责 |
|---|---|
| [weread-app](https://github.com/PseudoPower/weread-app/blob/main/docs/reader-integration.md) | 登录状态、扫码轮询与取消、书架分批同步和刷新、封面任务、踢线清理、进度冲突与缺章事件 |
| libweread | 微信读书协议调用、登录续期、v2 存储与同步冲突判断（`WR_WITH_IKB` 展开与批量状态查询） |
| eink-firmware | 挂载通用 Provider，注入 HTTP、存储事务钩子、网络状态、配网、调度、文件系统、字体、图像、显示、输入和电源管理 |

保留现有设备回退路径，按 [TODO](../TODO.md) 中的实机条件决定旧代码退役时间。

- [x] 阅读器构建实际使用的板端代码不再自行轮询二维码、决定登录成功后的跳转、遍历书架批次或调度封面下载。网络设置仍通过 `PalSysOpenNetworkSettings` 进入系统 `NetworkScreen::Create`（`470-reader` 与 `397-reader` ELF 符号表已确认零旧装饰器符号，仅保留 `kEsp32WraHttpBackend` 与 `kEsp32WraPlatformHooks`）。
- [x] 从未登录状态测试扫码、取消、重新登录、两批以上书架刷新与断网重开（主机模拟已通过：`test_eink_pal_integration.py` Test 4A 使用与桌面/插件一致的模拟协议响应与 `SdAccessTransaction` 钩子；470/397 实机 **待实机验证**）。
- [x] 记录使用的子模块版本。用 [构建入口](../tools/firmware/build_board.py) 分别构建 `470`、`470-reader`、`470-reader-single` 和 `397-reader`，确认三个阅读器配置均启用 `CONFIG_WR_WITH_IKB=y`（原厂 `470` 未启用），完整编译并链接阅读界面和通用 Provider。

## P1 慢网下的本地阅读

- [x] 在已缓存章节启动后台进度同步（`WRA_JOB_PUSH_SYNC`），暂停模拟网络响应。放行之前，下一页已提交显示且本地 `.wrp`/`.wrq` 已更新；网络恢复后旧回执不覆盖用户刚读到的位置（主机模拟已通过：`test_eink_pal_integration.py` Test 4B；470/397 实机 **待实机验证**）。
- [x] 从云端非零位置打开待展开的 102 章，先翻到已缓存的 103 章，再让 102 章就绪。当前页面和关闭重开位置均留在 103；对照组停留在 102，补齐后恢复原云端文本锚点（主机模拟已通过：`test_eink_pal_integration.py` Test 4C；470/397 实机 **待实机验证**）。

## P2 补章完成与休眠相邻发生

[固件阅读界面](../main/ui/apps/weread/weread_screen.cc) 已接入 Wave 2 Fail-Closed `ibr_shell_resume` 与延迟重挂恢复（`TryResumeShellFromStandby`）：休眠前中止套接字、暂停壳层任务与 SD 字库；唤醒时若 SD 尚未挂载则置位 `pending_fs_reattach` 直接返回（零 SD 读取且不唤醒字库），挂载完成后由周期更新/按键/触控/唤醒回调重试 `ibr_shell_resume`，驱动 `wra_resume()` 重新核对当前占位章并无缝刷新；同时保留 `vk_home` 直接返回主页兜底路径。

- [x] 在 102 章已落盘但 UI 尚未消费通知的窗口触发休眠，确认新读写停止、卸卡前打开句柄数为零；首次挂载失败时返回 `IKB_ERR_IO`、零存储读取且保持挂起；成功挂载后再次 `ibr_shell_resume` 触发 `wra_resume()`，无需手动翻页或再次下载即可立即显示 102 章正确正文（主机模拟已通过：`test_eink_pal_integration.py` Test 1 & Test 4D；470/397 实机 **待实机验证**）。
- [x] 注入唤醒后才返回的休眠前旧任务，验证当前页面与进度不受影响；连续 3 轮休眠/失败挂载/重挂唤醒循环后，打开句柄数、已注册句柄数、内存占用与任务数均无增长（主机模拟已通过：`test_eink_pal_integration.py` Test 4D；470/397 实机 **待实机验证**）。

## 验收证据

### 1. 主机模拟（ASan + UBSan，`-Wall -Wextra -Werror`）

| 命令 | 结果 | 覆盖内容 |
|---|---|---|
| `python3 tools/checks/check_dependencies.py` | PASS | 942 文件、4,374 项目引用、48 条既有白名单、0 边界违规 |
| `python3 tools/firmware/test_eink_pal_integration.py` | PASS | Test 1（浅睡卸卡 0 句柄 + Fail-Closed 恢复 + 旧代次隔离）、Test 2（断电 `.ikc`/`.ikb` `.tmp`/`.bak` 原子恢复与非 InkBook `.bak` 保留）、Test 3（225+ 页图文浸泡压测：S31 `684×1216 I4` + S3 `480×800 I1` + 紧 PSRAM 512 KiB 水位守卫，0 泄漏）、Test 4A（P0 在线扫码/轮询取消/24 本两批书架/断网重开）、Test 4B（P1 慢网同步不阻塞翻页与 `.wrp`/`.wrq` 落盘）、Test 4C（P1 晚到补章防回跳与对照组精确锚点）、Test 4D（P2 落盘未消费即休眠 + 失败挂载零读卡 + 重挂免翻页直显 + 旧任务隔离 + 3 轮循环零增长）；任务栈契约审计（`ibr_io` 内部 SRAM + `vTaskDelete`，`ibr_pre` PSRAM + `vTaskDeleteWithCaps`）全部通过 |
| `python3 tools/firmware/test_weread.py`（已退役） | PASS | 13 项 `libweread` + 旧业务回归用例全部通过。脚本已随旧业务代码于 2027-01-01 删除，见 `external/libweread` 的测试 |
| `python3 tools/tests/test_lifecycle_fixes.py` | PASS | `render_lcd.c` 生命周期故障注入通过 |

### 2. 完整 ESP-IDF v6.1 固件构建与静态验收

| 构建目标 | 芯片 / 屏参 | `CONFIG_METALIO_READER` | `CONFIG_WR_WITH_IKB` | 应用固件体积 | 分区余量 / 校验 |
|---|---|---|---|---|---|
| `470` | ESP32-S31 (`684×1216` 4bpp) | unset | unset | 5,217,152 B (`0x4f9b80`) | 25,728 B free / `verify_470.py` PASS |
| `470-reader` | ESP32-S31 (`684×1216` 4bpp) | `y` | `y` | 3,988,992 B | 1,253,888 B free（较原厂节省 1,228,160 B / 23.5%）/ `verify_470.py` PASS |
| `470-reader-single` | ESP32-S31 (`684×1216` 4bpp 单槽) | `y` | `y` | 3,981,856 B | 605,664 B free；`font_data` 1,023,621 B（90,491 B free）；`user_font` 10.00 MiB @ `0x600000` / `verify_single.py` PASS |
| `397-reader` | ESP32-S3 (`480×800` 1bpp) | `y` | `y` | 3,634,320 B app + 200,835 B resources = 3,835,171 B OTA | 31% app slot free / `esptool --chip esp32s3 image-info` Checksum & Validation hash 均 valid |

编译零告警（`weread_screen.cc`、`weread_provider.c`、`rd_source_weread.c`、`ibr_shell.c`、`wr_ikc.c`、`wr_sync.c`、`ibr_pal_*`），`470-reader` 与 `397-reader` ELF 均已核对链接 `WeReadScreen::Create()`、`weread_provider_get`、`weread_provider_set_http_backend`、`weread_provider_set_platform_hooks`、`weread_provider_attach_client`、`rd_source_weread_create` 且不含已删除的板端重复在线业务符号。

### 3. 实机验收（待实机验证）

说明：`test_eink_pal_integration.py` 不编译 `weread_screen.cc` 与板级硬件驱动，以下整机项需在真机完成并补充实测记录：

| 设备型号 | 构建配置 | 网络条件 | 挂载结果 | 唤醒前后章节与偏移 | 结论 |
|---|---|---|---|---|---|
| 470（ESP32-S31） | `470-reader` / `470-reader-single` | 待实机验证 | 待实机验证 | 待实机验证 | **待实机验证** |
| 397（ESP32-S3） | `397-reader` | 待实机验证 | 待实机验证 | 待实机验证 | **待实机验证** |

## 第二轮复核与固件集成验收（主机与构建已通过：`891ca7c`；实机 **待实机验证**）

本轮基线升级至 `eink-firmware@891ca7c` 与四个匹配子模块版本：
- `external/inkbook`：`f7d9246`（`f7d9246707342058d66bca9e48cd00322d18c460`）
- `external/ibreader`：`30f5b51`（`30f5b5158ecbbba58bfcbfe821524ca628d7c175`）
- `external/libweread`：`e5a36f6`（`e5a36f647827e058e41e627e6f451749e7125db0`）
- `external/weread-app`：`9640299`（`96402994ba4f87015be985e9337c85dceb2cda91`）

已在 [主机集成用例](../tools/firmware/test_eink_pal_integration.cc) 中保留全部 Test 1–4D 对照组，并新增 **Static ABI V2 检查 + Test 5A–5F**（ASan + UBSan，`-Wall -Wextra -Werror`）。[weread_screen.cc](../main/ui/apps/weread/weread_screen.cc) 保持零改动、零新增板端在线/换算/冲突代码。

| 编号 | 主机 PAL 故障注入实测结果（`test_eink_pal_integration.py`） | 470 / 397 实机状态 |
|---|---|---|
| P0-1 (Test 5A) | **PASS**：阻塞扫码确认直接 `ibr_shell_destroy` 耗时 `0 ms (< 400 ms)`，`cancel_login=0`、`cancel_shelf=0`、`cancel_nvs=0`、`open_handles=0`；重登 `polls=3, login=1, shelf_ids=1, batches=2, books=24` | **待实机验证** |
| P0-2 (Test 5B) | **PASS**：注入 4 类故障（空数组/缺 1/重复顶替/错 ID），`syncbook_calls=12`，SD 旧 24 本与标题全部保留且无脏 `B25/meta.json`；恢复完整响应重试更新 24 本，单封面 HTTP 500 不影响选书 | **待实机验证** |
| P1-1 (Test 5C) | **PASS**：乙书 `gen=2, page=1, anchor=968` 未被关闭或切走；甲书延迟冲突 `auto_post=0, pending=1, blocked=1`；回到甲书可验证 `use_cloud 650=[610,882)` 与 `keep_local 610 (posts=1)`，`IBR_KEY_BACK` 正常关闭弹窗 | **待实机验证** |
| P1-2 (Test 5D) | **PASS**：S31 (`684×1216 I4`) 直接/离线/在线重开均落 `p1 [792,1698)` 含 1187，首翻 `(u8=1698, u16=791)`；S3 (`480×800 I1`) 均落 `p2 [1158,1741)` 含 1187，首翻 `(u8=1741, u16=806)`；云端基线保持 600 | **待实机验证** |
| P1-3 (Test 5E) | **PASS**：未挂载零读卡（`unmounted_sd_reads=0`）；重挂后仅拒绝偏移转换事务（`denied_conv=1`），恢复后单次 `WRA_ACT_RETRY_RELOAD` 落 `p1 [792,1698)`，重开仍正确，`dup_downloads=0, reloads=1`；3 轮循环句柄与任务零增长 | **待实机验证** |
| P2-1 (Test 5F) | **PASS**：7 章混合样本破坏 `book.ikb` 头后 101=已就绪、103=缺图均可读，104=损坏，就绪 `2/7`；原子替换完好整书恢复 `3/7`；1,000 章整书扫描 `opens=1, scans=1, index_reads=125` | **待实机验证** |
| ABI (Static) | **PASS**：`weread/local/host` 均声明 `api_v=2`（`prov_sz=112 B, host_sz=80 B`），V1 在 `init` 前拒绝（`init=0`），`notify_chapter_ready_at(1973)` 返回 `IKB_OK` 落 `page=2 [1943,2916)`；三阅读器配置零告警静态链接 | 静态构建全通过 |

### 第二轮 ESP-IDF v6.1 空构建目录四目标复编结果（`891ca7c`）

| 构建目标 | 芯片 / 屏参 | `CONFIG_METALIO_READER` | `CONFIG_WR_WITH_IKB` | 应用固件体积 | 分区余量 / 校验 |
|---|---|---|---|---|---|
| `470` | ESP32-S31 (`684×1216` 4bpp) | unset | unset | `5,217,184 B` (`0x4f9ba0`) | `25,696 B` free / `verify_470.py` **PASS** |
| `470-reader` | ESP32-S31 (`684×1216` 4bpp) | `y` | `y` | `3,993,552 B` (`0x3cefd0`) | `1,249,328 B` free（较原厂省 23.5%）/ `verify_470.py` **PASS** |
| `470-reader-single` | ESP32-S31 (`684×1216` 4bpp 单槽) | `y` | `y` | `3,986,400 B` (`0x3cd3e0`) | `601,120 B` free；`font_data` `1,023,621 B`（`90,491 B` free）；`user_font` `10.00 MiB` / `verify_single.py` **PASS** |
| `397-reader` | ESP32-S3 (`480×800` 1bpp) | `y` | `y` | `3,638,784 B` app + `200,835 B` resources = `3,839,635 B` OTA | `1,604,096 B` (31%) app free / `esptool image-info` Checksum & Validation hash **valid** |

### 交付前检查

- [x] 主机模拟分别记录原有对照组（Tests 1–4D）和新增用例（Static ABI V2 + Tests 5A–5F）结果，`check_dependencies.py`、`test_eink_pal_integration.py`、`test_weread.py`、`test_lifecycle_fixes.py` 全绿；确认板端 [weread_screen.cc](../main/ui/apps/weread/weread_screen.cc) 零新增独立扫码、书架、进度换算或冲突处理流程。
- [x] 通过 [build_board.py](../tools/firmware/build_board.py) 在空构建目录重新构建 `470`、`470-reader`、`470-reader-single`、`397-reader`，复查依赖边界、三阅读器 `CONFIG_WR_WITH_IKB=y`、`470` 关闭阅读器、ELF 符号表与分区余量全部通过。
- [ ] 实机结果按上表编号补录，区分可控故障注入和设备上实际执行的操作。未跑的组合保持 **待实机验证**。

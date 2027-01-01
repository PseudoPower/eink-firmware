# 电子书上的 CartOS

`runtimes/cartos` 是与现有阅读固件并列的第二个固件。两者同仓、同分区表，各占一个 5 MiB 应用槽，不共用构建目录。默认构建仍是原来的固件。

```sh
git submodule update --init external/cartos external/cartvm external/ibreader external/inkbook
python tools/firmware/build_board.py 470-cartos   # ESP32-S31
python tools/firmware/build_board.py 397-cartos   # ESP32-S3
```

桌面以 `.cart` 形式编译，两种芯片都需要 `riscv32-esp-elf-gcc`。找不到时用 `CARTOS_RISCV_CC` 指定。联调另一份 CartOS 源码时，把环境变量 `CARTOS_DIR` 指向它。

> 尚未在真机上运行。只适用于 `partitions/16m.csv` 的双槽设备。单槽设备（[LinkUI](470-reader-linkui.md)、`470-reader-single`）没有第二个槽，烧录会覆盖原应用，也无法切回。

## 组成

| 部分 | 来源 |
| --- | --- |
| 核心、界面、应用 | `external/cartos`，以一个 ESP-IDF 组件编译 |
| 墨水屏、触摸 | `components/eink_bsp`，经 CartOS 的 `ports/esp32_eink` |
| 电源、待机、存储、按键采样 | 直接编译 `main/boards/common`、`main/infra`、`main/sysmgmt` 中的源码 |
| 启动顺序 | `board_470.cc`、`board_397.cc`，与旧固件的板级构造一致，改动时两处都要核对 |
| `sysmgmt/` 对运行时的需求 | `hooks.cc` 实现 `RuntimeLifecycleHooks` |
| 没有的部分 | `left_out/`：无线网络、写到卡上的日志、按键自定义、书籍资料整理 |

旧固件的 `ui/`、`business/` 与 LVGL 适配都不编译。FatFS 与 NVS 的链接包装保留，待机前仍能排空读写。

何时休眠由 CartOS 的设置决定。`PowerPolicy` 自己的无操作计时设为七天，实际的待机、唤醒与关机流程仍由它执行。

## 写入设备

**不要使用构建结尾提示的整机烧录命令**，它会改写引导程序、分区表，并覆盖 `ota_0` 中的应用。先备份整片 Flash，确认分区表与 `partitions/16m.csv` 一致，以及旧固件在哪个槽，再把 CartOS 写进另一个槽。旧固件在 `ota_0` 时：

```sh
python $IDF_PATH/components/app_update/otatool.py --port <串口> write_ota_partition --slot 1 --input build/470-cartos/CartOS-Reader.bin
python $IDF_PATH/components/app_update/otatool.py --port <串口> switch_ota_partition --slot 1
```

第二条命令换成 `--slot 0` 即可从电脑切回。

## 切回原来的固件

切换入口都不依赖桌面、字体和存储卡：

- **按住 BOOT 键五秒**，随时有效，界面卡住时也有效。开机时不要按住它，那会进入下载模式。待机时先按电源键唤醒。
- **连续三次启动都没有画出桌面**时自动切换。桌面首次画出后计数清零。

切换前会校验另一个槽的整个镜像，无效时留在当前固件。397 的引导程序开启了自动回滚，桌面画出后才确认本镜像有效。

从旧固件回到 CartOS 目前只能从电脑切换，见上一节。旧固件在线升级会写入另一个槽，也就是覆盖 CartOS。

## 按键

| 按键 | 作用 |
| --- | --- |
| 电源短按 / 长按 | 待机与唤醒 / 关机 |
| BOOT 短按，盖板中间键 | 回桌面 |
| 音量键 | 阅读时翻页，其他时候调音量 |
| 盖板左键、右键 | 阅读时翻页，其他时候为返回、下一页 |

## 存储卡

| 内容 | 位置，取第一个存在的目录 |
| --- | --- |
| 书 | `metalio/e-ink/books`、`books`、卡的根目录 |
| 歌 | `music`、`mp3`、卡的根目录 |
| 应用 | `apps/*.cart` |

## 尚未提供

网络、模拟 U 盘、前光调节、声音。前光沿用旧固件保存的亮度与色温。音乐应用可以操作，但没有声音。

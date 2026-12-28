# 470-reader-single 单槽主力阅读版（10 MiB ROM 字库）

本配置面向 16 MiB Flash 的 Metalio 470（ESP32-S31）单槽主力使用场景（包括原机运行 LinkUI 的 470 设备），在保留完整持久化 Flash NVS 与微信读书/本地阅读体验的同时，释放原双槽 `ota_1` 的 5 MiB 与多余高精位图空间，提供独立的 **10 MiB `user_font` ROM 字库分区**，支持将 SD 卡 `.ttf`/`.otf` 字体直接烧入 Flash 并通过 ESP32-S31 XIP `esp_partition_mmap` 零拷贝渲染。

> **重要提醒**：整机刷入单槽分区表会覆盖原机引导、分区表与数据分区。**操作前务必先完成完整 16 MiB 原机 Flash 备份并校验 SHA-256**（方法见 [weread-470.md](weread-470.md#备份主控-flash)）；只要保留该 16 MiB 完整备份，随时可通过 `esptool write-flash 0x0 <备份.bin>` 100% 还原原机 LinkUI。

## 16 MiB 单槽分区布局（[470-single.csv](../partitions/470-single.csv)）

所有 XIP/mmap 分区均严格按 64 KiB MMU 页边界对齐：

| 分区 | 类型 / 子类型 | 起始偏移 | 大小 | 说明 |
| --- | --- | --- | ---: | --- |
| `nvs` | `data / nvs` | `0x009000` | `24 KiB` | 持久化 Flash NVS（Wi-Fi、微信读书会话、系统与阅读字体偏好） |
| `otadata` | `data / ota` | `0x00F000` | `8 KiB` | 启动数据 |
| `phy_init` | `data / phy` | `0x011000` | `4 KiB` | 射频校准数据 |
| `ota_0` | `app / ota_0` | `0x020000` | `4,480 KiB` (`4.375 MiB`) | 单槽阅读版主程序（已屏蔽原厂在线双槽 OTA 入口） |
| `resources` | `data / spiffs` | `0x480000` | `384 KiB` | 界面图标资源（`mmap_assets`） |
| `coredump` | `data / coredump` | `0x4E0000` | `64 KiB` | 崩溃转储 |
| `font_data` | `data / 0x40` | `0x4F0000` | `1,088 KiB` (`1.06 MiB`) | 保底内置字库（自动生成 `font_single.fontpack`，含全部 UI 25/30px 字形、18/28/36px 数学时钟字形及全部 3,755 个 GB2312 一级汉字 30px） |
| `user_font` | `data / 0x41` | `0x600000` | **`10 MiB`** (`10,485,760 B`) | **用户 ROM 矢量字库分区**（`MRFONT1` 容器，4 KiB 头部 + 最高 `9.996 MiB` TTF/OTF 负载） |

硬件默认值兼容 LinkUI 470：初始 VCOM 为 `1290 mV`（保留手动/SD `vcom.txt` 调节能力）、IO 扩展 `P0.6` 保持输入、电量使用电压放电曲线（不写 BQ27220 EEPROM）、移除触控固件升级包、常规 SD 目录为 `/sdcard/metalio/e-ink/`。

## 构建与校验

激活 ESP-IDF 6.1 环境后在仓库根目录运行：

```sh
python tools/firmware/build_board.py 470-reader-single
python tools/firmware/verify_single.py
```

`build_board.py 470-reader-single` 会自动调用 [single_fontpack.py](../tools/firmware/single_fontpack.py) 从 `main/assets/fonts/font.fontpack` 生成约 `1,000 KiB` 的 `build/470-reader-single/font_single.fontpack`，并写入 `flash_args` 的 `0x4f0000` 地址。

## 两种方式把字体烧入 10 MiB ROM

### 方式一：在设备「设置 → 系统字体」直接把 SD 字库烧入 ROM（推荐）

1. 将体积不超过 `10.0 MiB`（`10,481,664` 字节）的 `.ttf`/`.otf` 字体放到 SD 卡 `metalio/e-ink/fonts_ttf/`。
2. 如果原字体超过 10 MiB（例如 `12.14 MiB` 的完整 `华文楷体.ttf`），可用仓库自带的零依赖纯 Python 工具 [subset_ttf.py](../tools/firmware/subset_ttf.py) 无损裁剪子集并去掉墨水屏无需的 hinting 字节码：
   ```sh
   # 生成 ~8.12 MiB 的简繁全常用字子集（GB2312 + Big5 常用繁 + 标点/英文/日文，共 16,674 字形）
   python tools/firmware/subset_ttf.py "/path/to/华文楷体.ttf" \
     -o "华文楷体-ROM.ttf" --preset gb2312-big5
   ```
   也支持 `--preset gb2312`（约 `3.25 MiB`，6,763 简体常用字 + 符号）或 `--extra-chars "..."` 追加自定义生僻字。
3. 在设备打开 **设置 → 系统字体**，点击该字体进入预览页，点击底部的 **「烧入 ROM (X.X MB / 10.0 MB)」**：
   - 烧录在内部 DRAM 栈任务（`TaskDomain::Storage`）执行，先擦除头部扇区保证断电安全，再流式写入正文并做整包 CRC32 回读校验，最后才提交 4 KiB `MRFONT1` 头部扇区；
   - 烧录完成后自动通过 `esp_partition_mmap` 零拷贝 XIP 映射并设为系统字体；此后**拔掉 SD 卡冷启动**也能在系统界面、本机原生阅读器和微信读书排版菜单中直接使用该 ROM 字体（`A-`/`A+` 20–60 px 动态缩放，不占 2 MiB PSRAM 读缓冲）。
   - 如需更换或清除，在 **设置 → 系统字体** 点击 ROM 字体行选择「清除 ROM 字体」或直接对新字体重新点击「烧入 ROM」。

### 方式二：USB 烧录固件时一并刷入 `user_font`（`0x600000`）

用 [subset_ttf.py](../tools/firmware/subset_ttf.py) 的 `--rom-out` 参数可直接打包带 `MRFONT1` 校验头的分区镜像：

```sh
python tools/firmware/subset_ttf.py "/path/to/华文楷体.ttf" \
  -o "华文楷体-ROM.ttf" --preset gb2312-big5 \
  --rom-out build/470-reader-single/user_font.bin
```

### USB 烧录到真机

**先确认已保存完整 16 MiB 原机备份！** 然后进入 `build/470-reader-single` 目录刷入基础 6 分区（以及可选的 `user_font.bin`）：

```sh
cd build/470-reader-single
PORT=/dev/cu.usbmodemXXXX
python -m esptool --chip esp32s31 -p "$PORT" -b 460800 --before default-reset --after hard-reset --no-stub \
  write-flash "@flash_args"

# 可选：直接通过 USB 将打包好的 user_font.bin 写入 0x600000（也可之后在设备设置页从 SD 卡烧录）
python -m esptool --chip esp32s31 -p "$PORT" -b 460800 --before default-reset --after hard-reset --no-stub \
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m \
  0x600000 user_font.bin
```

后续仅更新单槽固件代码时，无需覆盖 `nvs` 与 `user_font`，只刷新应用槽即可：

```sh
python -m esptool --chip esp32s31 -p "$PORT" -b 460800 --before default-reset --after hard-reset --no-stub \
  write-flash --flash-mode dio --flash-size 16MB --flash-freq 80m \
  0x20000 build/470-reader-single/Metalio-E-Ink4-Plus.bin
```

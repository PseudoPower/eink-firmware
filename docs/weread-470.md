# WeRead 固件起点 · Metalio 470

本仓库保留 [Metalio 2.0.94 原始提交](https://github.com/CloudZao/Metalio-E-INK4-Plus/tree/8c3359f45a3ce88080d84ea584dce69afa112ff4) 和原厂构建入口。本文对应 470 国内版、ESP32-S31 和 16 MB Flash。普通版 397 使用 ESP32-S3，两者镜像不可混用。

## 获取源码

```sh
git clone --recurse-submodules git@github.com:PseudoPower/weread-firmware.git
cd weread-firmware
```

已有工作副本用 `git submodule update --init --recursive` 恢复仓库记录的版本。子模块使用相对地址 `../libweread.git`，克隆者需要对组织的两个私有仓库都有读取权限。

[external/libweread](../external/libweread) 在该基线固定到 [baab755](https://github.com/PseudoPower/libweread/commit/baab75567d90e95684e1a629bc725623388377a4)。C 组件位于其下的 `libweread/`。该版本只声明了 esp32s3，两个 470 配置均未编入微信读书功能。

## 准备工具链

本次在 Apple Silicon 上使用 Python 3.12.16、[ESP-IDF v6.1](https://github.com/espressif/esp-idf/tree/fff9895c82d744c7237be8847347bdd1b07c6643)、RISC-V GCC 15.2.0、CMake 4.0.3 和 Ninja 1.12.1。首次安装前让 `python3` 指向 Python 3.12。macOS 使用独立命令行工具时可在当前终端执行 `export DEVELOPER_DIR=/Library/Developer/CommandLineTools`。

```sh
export IDF_TOOLS_PATH="$HOME/esp/tools-6.1"
git clone -b v6.1 --depth 1 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git "$HOME/esp/v6.1"
"$HOME/esp/v6.1/install.sh" esp32s31
python3 "$HOME/esp/v6.1/tools/idf_tools.py" install ninja cmake
. "$HOME/esp/v6.1/export.sh"
python -m pip install "qoi-conv==1.0.2" "numpy==2.5.5" "Pillow==13.0.0"
python -m pip check
```

`esp_mmap_assets` 2.0.1 在拆分 PNG 时也会导入 `qoi-conv.qoi`。如果 `resources.bin` 构建报错 `No module named 'qoi-conv'`，请在激活后的 IDF Python 环境中执行上面的 pip 命令。

## 两种配置

- `470` 保留原厂国内版功能。两种配置沿用相同的 ESP32-S31、面板、字库、资源和 `partitions/16m.csv`。
- `470-reader` 使用 Wi-Fi，保留本地阅读、SD 卡、传书、前光、触控、振动、时钟、待机、系统更新和非音频应用。原厂 OTA 服务仍可提供原厂更新，确认安装会覆盖阅读版。
- 阅读版不启动蜂窝网络，不改写原有网络模式。移除电话、短信、蓝牙翻页器、蓝牙音频及其升级服务、AI 助手、WorkBuddy、MCP 和语音。听书、录音、播放、音频自检和老化测试中的播放环节一并移除。ELF 应用仍使用原来的接口布局，宿主不提供播放和录音能力。依赖这些能力的应用无法使用。
- 首次引导跳过设备绑定。BOOT 短按在阅读时打开设置，原音量加减键默认翻到上一页和下一页。读取原有按键配置时，移除不可用动作，保留其余动作和主动留空的绑定。若非空绑定被全部移除，则使用该键对应的新默认值。
- 保留共享电源、功放关闭控制和 UART1 上的 VCOM 校准协议。阅读版不启动音频工作线程。外部芯片的实际耗电和校准应答需要实机测量。原有蓝牙翻页器的配置校验独立保留，以便读取旧设置。

## 构建与验证

每次新开终端后，在固件仓库根目录执行以下命令。已激活相同 IDF 的终端可从 `idf.py --version` 开始。

```sh
export IDF_TOOLS_PATH="$HOME/esp/tools-6.1"
export IDF_PYTHON_ENV_PATH="$IDF_TOOLS_PATH/python_env/idf6.1_py3.12_env"
. "$HOME/esp/v6.1/export.sh"
idf.py --version
test -f dependencies.lock || cp tools/firmware/locks/470.lock dependencies.lock
python tools/firmware/build_board.py 470
python tools/firmware/build_board.py 470-reader
python tools/firmware/verify_470.py
```

[470 依赖快照](../tools/firmware/locks/470.lock) 对应这次基线。根目录 `dependencies.lock` 和 `managed_components/` 由各板型共享，复现基线建议用全新工作副本。不要在同一工作副本并发构建其他板型。默认镜像含编译时间，重新构建后哈希可能不同。

验证脚本使用默认目录，核对两份 sdkconfig、分区表、六个烧录文件的偏移和大小、引导与应用镜像校验值、ELF 哈希和关键符号。它依赖上面的工具链及当前优化设置。ESP-IDF 可能仍会生成共用的 SDK 和第三方静态库，可通过最终 ELF 判断实际链接内容。

应用和调试符号分别位于 `build/470/` 和 `build/470-reader/` 下的 `Metalio-E-Ink4-Plus.bin` 和同名 `.elf`。两份应用同名，取用时注意目录。分区文件和偏移量见对应目录的 `flash_args`，其中还引用了仓库内的字库。当前只完成了编译和镜像校验，尚未上板。原厂 [config.h](../main/boards/metalio-e-ink4-plus/config.h) 启用 `BOARD_TOUCH_UPGRADE_ON_BOOT`，实测前应核对面板和设备版本并备份原机数据。

## 本次构建的空间余量

| 配置 | 应用镜像（字节） | 每个 5 MiB OTA 槽剩余（字节） | 静态 DIRAM（字节） |
| --- | ---: | ---: | ---: |
| `470` | 5,191,008 | 51,872 | 240,700 |
| `470-reader` | 3,777,984 | 1,464,896 | 198,536 |

阅读版应用缩小约 27.2%。两个 OTA 槽都要独立容纳完整应用，不能合并计算余量。两个版本的资源均占 305,174 字节，字库均占 4,985,431 字节。静态 DIRAM 取自 `python -m esp_idf_size build/470-reader/Metalio-E-Ink4-Plus.map` 和原厂对应的映射文件。运行时的堆、任务栈和 PSRAM 峰值需要另行上板测量。

## 上板检查

首次启动先检查校准读取、前光、触控和翻页键，再验证旧配置导入、Wi-Fi 连接、SD 卡图书和 EPUB 图片、横竖屏菜单、自动翻页、待机唤醒及关机。确认老化测试仍能显示 SD 卡预览，固件不会请求音频或等待蜂窝模块。测量稳定待机电流和联网阅读的最小剩余堆。

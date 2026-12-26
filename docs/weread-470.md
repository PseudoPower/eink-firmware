# WeRead 固件起点 · Metalio 470

本仓库保留 [Metalio 2.0.94 原始提交](https://github.com/CloudZao/Metalio-E-INK4-Plus/tree/8c3359f45a3ce88080d84ea584dce69afa112ff4) 和原厂构建入口。本文对应 470 国内版、ESP32-S31 和 16 MB Flash。普通版 397 使用 ESP32-S3，两者镜像不可混用。

## 获取源码

```sh
git clone --recurse-submodules git@github.com:PseudoPower/weread-firmware.git
cd weread-firmware
```

已有工作副本用 `git submodule update --init --recursive` 恢复仓库记录的版本。子模块使用相对地址 `../libweread.git`，克隆者需要对组织的两个私有仓库都有读取权限。

[external/libweread](../external/libweread) 在该基线固定到 [baab755](https://github.com/PseudoPower/libweread/commit/baab75567d90e95684e1a629bc725623388377a4)。C 组件位于其下的 `libweread/`。该版本只声明了 esp32s3，当前 470 构建保留原厂组件列表，尚未编入微信读书功能。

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

## 构建与验证

每次新开终端后，在固件仓库根目录执行以下命令。已激活相同 IDF 的终端可从 `idf.py --version` 开始。

```sh
export IDF_TOOLS_PATH="$HOME/esp/tools-6.1"
export IDF_PYTHON_ENV_PATH="$IDF_TOOLS_PATH/python_env/idf6.1_py3.12_env"
. "$HOME/esp/v6.1/export.sh"
idf.py --version
test -f dependencies.lock || cp tools/firmware/locks/470.lock dependencies.lock
python tools/firmware/build_board.py 470
python -m esptool --chip esp32s31 image-info build/470/Metalio-E-Ink4-Plus.bin
```

[470 依赖快照](../tools/firmware/locks/470.lock) 对应这次基线。根目录 `dependencies.lock` 和 `managed_components/` 由各板型共享，复现基线建议用全新工作副本。不要在同一工作副本并发构建其他板型。默认镜像含编译时间，重新构建后哈希可能不同。

应用和调试符号分别位于 `build/470/Metalio-E-Ink4-Plus.bin` 和同名 `.elf`。分区文件和偏移量见 `build/470/flash_args`，其中还引用了仓库内的字库。当前只完成了编译和镜像校验，尚未上板。原厂 [config.h](../main/boards/metalio-e-ink4-plus/config.h) 启用 `BOARD_TOUCH_UPGRADE_ON_BOOT`，实测前应核对面板和设备版本并备份原机数据。

## 本次构建的空间余量

| 文件 | 占用（字节） | 可用上限（字节） | 剩余（字节） |
| --- | ---: | ---: | ---: |
| 应用 | 5,190,848 | 5,242,880 | 52,032 |
| 资源 | 305,174 | 409,600 | 104,426 |
| 字库 | 4,985,431 | 5,242,880 | 257,449 |

IDF 会提示应用分区只剩约 1%。两个 OTA 槽都要能独立容纳完整的应用。接入书源时应分别测量组件、网络和界面代码的增量，保留分区检查。

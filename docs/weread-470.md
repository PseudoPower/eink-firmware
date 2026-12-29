# WeRead 固件起点 · Metalio 470

本仓库保留 [Metalio 2.0.94 原始提交](https://github.com/CloudZao/Metalio-E-INK4-Plus/tree/8c3359f45a3ce88080d84ea584dce69afa112ff4) 和原厂构建入口。本文对应 470 国内版、ESP32-S31 和 16 MB Flash。普通版 397 使用 ESP32-S3，两者镜像不可混用。

**原机运行 LinkUI 的单槽 470 请先看[单槽实验版说明](470-reader-linkui.md)（无损验硬件）或[单槽主力版说明](470-reader-single.md)（持久化 Flash NVS + 10 MiB ROM 字库分区）。** 本页的整机烧录步骤仅适用于已核验的双槽布局。单槽设备使用这些步骤会覆盖原机引导、分区和数据。

## 获取源码

```sh
git clone --recurse-submodules git@github.com:PseudoPower/weread-firmware.git
cd weread-firmware
```

已有工作副本用 `git submodule update --init --recursive` 恢复仓库记录的版本。子模块使用相对地址 `../libweread.git`，克隆者需要对组织的两个私有仓库都有读取权限。

[external/libweread](../external/libweread) 在本次更新到 [75de19b](https://github.com/PseudoPower/libweread/commit/75de19b1a84289c19d2c959739fe5e164d1d1814)。其下的 `libweread/` 是 ESP-IDF 组件，提供 ESP32-S31 支持、可取消的 HTTPS 请求、离线封面键、`.wrc` 单章离线容器、整书 `.epub` 打包与稳定存储键（`wr_offline_key`/`wr_offline_path`/`wr_epub_key`）以及 PNG/JPEG 尺寸探测（`wr_image_probe_size`）。`470-reader` 和 `470-reader-linkui` 加载它。请以当前固件提交记录的子模块版本为准。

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

## 双槽配置

- `470` 保留原厂国内版功能。两种配置沿用相同的 ESP32-S31、面板、字库、资源和 `partitions/16m.csv`。
- `470-reader` 增加独立的微信读书入口，使用 Wi-Fi，保留本地阅读、SD 卡、传书、前光、触控、振动、时钟、待机、系统更新和非音频应用。原厂 OTA 服务仍可提供原厂更新，确认安装会覆盖阅读版。
- 阅读版不启动蜂窝网络，不改写原有网络模式。移除电话、短信、蓝牙翻页器、蓝牙音频及其升级服务、AI 助手、WorkBuddy、MCP 和语音。听书、录音、播放、音频自检和老化测试中的播放环节一并移除。ELF 应用仍使用原来的接口布局，宿主不提供播放和录音能力。依赖这些能力的应用无法使用。
- 首次引导跳过设备绑定。BOOT 短按在阅读时打开设置，原音量加减键默认翻到上一页和下一页。读取原有按键配置时，移除不可用动作，保留其余动作和主动留空的绑定。若非空绑定被全部移除，则使用该键对应的新默认值。
- 保留共享电源、功放关闭控制和 UART1 上的 VCOM 校准协议。阅读版不启动音频工作线程。外部芯片的实际耗电和校准应答需要实机测量。原有蓝牙翻页器的配置校验独立保留，以便读取旧设置。

- 两个阅读版都移除 FT6336U 触控升级包和升级流程。原厂 `470` 保持原有升级行为。

## 微信读书

在设置中连上 Wi-Fi，等待设备对时。从桌面或阅读主题的应用页进入「微信读书」，点「微信扫码登录」，用手机微信扫描并确认。登录成功后自动同步书架。翻页键或触屏可翻页，点书名查看章节目录，返回会保留当前书架页。书架和目录均可手动刷新。点章节标题阅读正文，联网打开过的文字章节可在本机断网续读。

- `main/ui/apps/weread/` 在 UI 线程更新 LVGL 控件。进入、刷新、选择书籍、批量缓存或打包 EPUB 时向 `main/business/weread/` 投递工作；离页时停止接收旧结果并打断长轮询，待机暂停时释放动态字体与传输任务、保留书架/目录/当前阅读页与字节偏移，唤醒后自动恢复。已经确认的注销会继续完成本地写入。
- `TaskDomain::WeRead` 串行处理请求，内部 RAM 任务栈为 16 KiB，空闲时释放。协议缓冲申请 PSRAM。每批请求 20 本书，书架上限 4096 本，单本目录上限 16384 条。书架 ID 响应上限 512 KiB，单批详情或目录响应上限 2 MiB。快照逐行处理，完整书架和当前目录仍需驻留内存。
- 设备 ID 和会话保存在 NVS 的 `weread` 命名空间。重启后自动恢复，访问令牌过期时尝试续期一次，凭据失效后重新扫码。沿用现有开发配置，NVS 和 Flash 未启用静态加密。退出登录会清除会话并保留设备 ID 和 SD 缓存，阅读版的恢复出厂设置会清除上述 NVS 命名空间和已挂载卡上的缓存。
- SD 根目录为 `/sdcard/weread/<账号散列>/`（检测到旧版 `/sdcard/metalio/e-ink/settings/system/weread` 目录时首次访问自动迁移）。书架是 `shelf.jsonl`，目录是 `toc-<书籍 ID 与版本的散列>.jsonl`。书架和目录是可读的明文，账号散列只用于隔离。仅保存显示字段和封面键，不写入令牌或签名链接。
- 每次进入先读取已有快照，再尝试联网。校验格式版本、行数和 CRC 后才接受缓存。完整同步成功后才提交临时文件，中断时可读上次快照或替换过程留下的备份。没有可写 SD 卡时仍可在线浏览书架和目录，界面会提示无法落盘。
- 每页展示 5 本书或 10 条目录。只为当前页按需获取封面，按缓存键复用 `.img` 文件。逐张解码，压缩数据读入上限 384 KiB，缩略图最大 110 × 144。无法获取或解码时显示序号，翻页和查看目录不依赖封面。

### 正文、排版、批量缓存与整书 EPUB

- 点目录行进入 684 × 1216 沉浸全屏正文（默认隐藏状态栏、标题栏和页脚，菜单底部可恢复页脚）。点屏幕左/右三分之一或使用翻页键翻页，点屏幕中央或短按 BOOT 打开悬浮菜单与排版面板。到章末继续向后会打开下一章，从章首向前会回上一章末页。点菜单「目录」回到当前章节所在页，关闭菜单后按 Home 返回书架，「续读」和标有「续」的章节行可恢复最近一次位置。
- 排版设置复用本机阅读偏好（`BookReaderPrefs`）并持久化微信读书专用字体模式和页脚、预载开关（NVS `reader/wr_font_mode` 和 `reader/wr_flags`，通过 `TaskDomain::Storage` 写入）。支持切换内置 `25px`/`30px` 字体或 SD 卡 `fonts_ttf/*.ttf|.otf`（支持 `A-`/`A+` 20–60 px 动态调字号）与 `fonts/*.ef`，并支持行距、段距（`0/20/36/56 px`）、边距、首行缩进、两端对齐、插图开关与文字抗锯齿。内置字库与 TTF 运行时对零宽格式字符和非常规空格做了无方块处理；如需补全内置 5 MiB Flash 字库未收录的生僻字或繁体字，可将完整中文字体放入 SD 卡 `metalio/e-ink/fonts_ttf/` 后在菜单中选择。
- `weread_reading.cc` 通过 libweread 的元素流接口读取本账号有权访问的 EPUB 或 TXT 章节（每章上限 512 KiB，UTF-8 完整性校验通过后才发布），支持提取多级标题、脚注（正文内显示 `[注N]`，菜单顶栏及可选页脚提供「注」入口）和章内插图（通过 `wr_image_probe_size` 预排版尺寸，解码为 L8 灰度图、总像素预算 2 MiB PSRAM 并按 `EpdContentRole::Illustration` 渲染）。暂不渲染 PDF。
- 打开章节按优先级查本地缓存：整书 `book.epub` → 单章图文容器 `<UID>.wrc`（TXT 使用 `<UID>t.wrc`）→ 纯文本 `<UID>.wrt` → 原始加密包 `<UID>.wrz`（TXT 使用 `<UID>t.wrz`，离线展开为 `.wrc` + 已验证 `.wrt` 供后续零解压直读）→ 联网拉取并直接保存 `.wrz` 后展开（写盘失败回退为纯文本或仅在线展示）。读取失败不会用部分内容替换上一次的有效页面。所有本地快照、`.wrt`、`.wrz` 与 `.wrp` 均采用临时文件、刷盘、替换与备份回退。请勿公开虚拟卡和登录凭据。
- 正文打开约半秒后，后台尝试预载下一章。只保留一个候选章节，翻到该章时复用已完成或进行中的请求。无网络时仍可预载本地缓存，未缓存的付费章节不会自动请求。切换书籍、离开正文、关闭预载或进入待机时取消并释放候选章节。
- 联网目录的「离线」面板可下载全书，或从阅读位置开始下载固定的 20 章。根据目录 UID 和 SD 卡现有文件重新计算缺失章节，暂停和失败重试都保留已完成内容。WRT 和 WRC 遇到单章离线受限或需要购买时跳过该章，继续处理后面的章节。面板分别显示新增、需购买和受限的数量，并标出第一处受限的目录序号。连续三次普通失败或遇到存储、会话等错误时停止。整书 EPUB 只有全部章节齐全才会生成。整书 EPUB 的生成和导出独立于分章缓存。
- 在目录点「离线」（已有 EPUB 时显示「EPUB」）可选择「缓存全书（原包 WRZ）」或「全书缓存为 WRT 纯文本」。原包下载支持所有有阅读权限的书（包括带 `encryptKey` 加密的出版书），下载原始章节响应与加密头打包成带 CRC32 校验的 `WRZ1` 文件，阅读到对应章节或生成 WRT 时再离线展开为 `.wrc`/`.wrt`。整书 EPUB 导出仍仅限未加密书籍。断网时 WRT 转换只处理已有的完整本地来源（EPUB/WRC/WRZ）。
- 每章写在 `/sdcard/weread/<账号目录>/books/<书目录>/v<版本>/chapters/<UID 整除 256>/<UID>.wrt`。WRT1 文件由魔数、正文长度、CRC32 和 UTF-8 正文组成。每个分目录的 `wrt.idx` 以 `(UID % 256) * 12` 为偏移，按小端写入 UID 加一、长度和 CRC32 三个 32 位整数。索引不含正文，随章节缓存清除。暂停后重新启动任务，会跳过目录中已通过完整性校验且记录匹配的章节。旧试读、损坏的文件和未写完的记录不会计入 WRT 完成数。
- 目录中的「已缓存」表示本地有可读内容。下载面板分别显示 WRT 和图文数量。保留插图与脚注请选「缓存全书图文（WRC）」或生成 EPUB。
- 每个账号和书籍版本各自保存一份 `progress/<书目录>-v<版本>.wrp`。WRP1 存章节 UID 和 UTF-8 字节位置，WRP2 增加章节序号、总章数、章内页码、章内页数和保存序号。WRP3 在 CRC32 前追加 64 位小端时间戳，三种格式长度分别为 16、36、44 字节。无可用时钟时可能写 WRP2。重新排版保留文字锚点，预载不推进进度。
- 书架「设置」可切换自动同步或手动同步。自动模式下，翻页时先把位置、UTF-16 章内偏移、上次确认的云端快照和待传状态写入同名 `.wrq` 文件，再写书签。WRQ1 是带 CRC32 的 92 字节小端记录，不含正文和登录令牌。中途断电后可从已提交的记录修复较旧的书签。两个文件都应按私人数据保管。
- 在微信读书页面内，联网、唤醒、切章、退出正文或翻满 8 页时尝试补传。空闲时每分钟重试。服务器回读的章节 UID 和 UTF-16 偏移均吻合才确认同步。请求期间继续翻页只更新基线，较新的本地位置保留待传。已确认的位置不会重复上报。
- 云端自上次确认后有变化，或本机缺少基线而云端已有位置时，自动上传会暂停。重启、休眠和排序不应覆盖待传进度。打开目录的「进度」，核对后选择云端续读，或先从本地续读再手动上传。手动上传前会重新比对云端快照和 SD 书签。服务端接口缺少原子条件写入，另一设备在最后一次查询与提交之间写入仍可能竞争。不要同时在两台设备上翻同一本书做验收。
- 书架「缓存」面板匹配当前账号书架中的书籍版本与本地目录，按实际文件长度汇总 `.wrt`、`.wrt.bak`、`.wrc` 和整书 `.epub`。清除前要求确认，重新核对账号、挂载代次和文件名。目录、书架、进度、共用图片、旧版本和导出的书籍不会删除。统计不含找不到目录的文件和文件系统分配开销。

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
python tools/firmware/test_weread.py
```

[470 依赖快照](../tools/firmware/locks/470.lock) 对应这次基线。根目录 `dependencies.lock` 和 `managed_components/` 由各板型共享，复现基线建议用全新工作副本。不要在同一工作副本并发构建其他板型。默认镜像含编译时间，重新构建后哈希可能不同。

`tools/firmware/test_weread.py` 在本机用 C/C++17 编译器、zlib 和 IDF 已下载的 cJSON 运行。测试使用真实 C 核心和固件元数据代码、模拟 HTTP 和键值存储，以及临时文件。覆盖扫码状态、重建客户端、401 自动续期、第二批请求中断、异常响应、离线读取、封面账号隔离、快照损坏、富文本章节（标题/脚注/插图）、`.wrc`/`.epub` 本地读取、UTF-8 分页、WRP1/2/3 进度恢复、WRQ1 校验、离线重试、同秒冲突、回读不一致和上传过程中的新翻页、整书暂停与重试、存储失败、正文 CRC 和退出。测试不连接真实账号，不覆盖 ESP-IDF 的 TLS、NVS 驱动和屏幕显示。

`verify_470.py` 使用默认目录，核对两份 sdkconfig、分区表、六个烧录文件的偏移和大小、引导与应用镜像校验值、ELF 哈希和关键符号。它依赖上面的工具链及当前优化设置。ESP-IDF 可能仍会生成共用的 SDK 和第三方静态库，可通过最终 ELF 判断实际链接内容。

应用和调试符号分别位于 `build/470/` 和 `build/470-reader/` 下的 `Metalio-E-Ink4-Plus.bin` 和同名 `.elf`。两份应用同名，取用时注意目录。分区文件和偏移量见对应目录的 `flash_args`，其中还引用了仓库内的字库。当前只完成了编译和镜像校验，尚未上板。原厂 [config.h](../main/boards/metalio-e-ink4-plus/config.h) 启用 `BOARD_TOUCH_UPGRADE_ON_BOOT`，实测前应核对面板和设备版本并备份原机数据。

## 本次构建的空间余量

| 配置 | 应用镜像（字节） | 每个 5 MiB OTA 槽剩余（字节） | 静态 DIRAM（字节） |
| --- | ---: | ---: | ---: |
| `470` | 5,190,992 | 51,888 | 240,700 |
| `470-reader` | 3,885,072 | 1,357,808 | 200,184 |

本次双槽阅读版应用比原厂小约 25.2%（节省 1,305,920 字节）。两个 OTA 槽都要独立容纳完整应用，不能合并计算余量。两个版本的资源均占 305,174 字节，字库均占 4,985,431 字节。静态 DIRAM 取自 `python -m esp_idf_size build/470-reader/Metalio-E-Ink4-Plus.map` 和原厂对应的映射文件。运行时的堆、任务栈和 PSRAM 峰值需要另行上板测量。

## 双槽设备首次 USB 烧录

**单槽 LinkUI 设备请勿执行下列烧录步骤。**

以下步骤用于国内版 Metalio E-Ink4-Plus 470。确认主控是 ESP32-S31、Flash 为 16 MB、触控为匹配原厂配置的 FT6336U。原厂配置启动时可能更新触控芯片固件，期间保持供电。主控 Flash 备份不包括触控芯片或 SD 卡。建议用备用卡，先备份 SD 数据。若设备开启了虚拟 U 盘，先在电脑安全弹出，再在设备关闭 USB 文件传输。使用支持数据传输的 USB 线。

### 识别设备

在已激活的 ESP-IDF 6.1 终端进入固件仓库。比较连接前后的串口列表，将示例端口换成实际新增的端口。不要使用蓝牙或系统调试端口。

```sh
python -m serial.tools.list_ports -v
PORT=/dev/cu.usbmodemXXXX
python -m esptool -p "$PORT" --no-stub flash-id
python -m esptool --chip esp32s31 -p "$PORT" --no-stub get-security-info
```

先尝试自动复位。若一直停在 Connecting，按设备的硬件复位方法让主控在 BOOT 按住时复位，随后松开 BOOT，重新检查端口。470 的 BOOT 对应 GPIO61。普通待机唤醒不一定会复位主控。参见[原厂烧录说明](https://github.com/CloudZao/Metalio-E-INK4-Plus/blob/main/README_zn.md#144-烧录与监视)和[乐鑫的启动模式说明](https://docs.espressif.com/projects/esptool/en/latest/esp32s31/advanced-topics/boot-mode-selection.html)。

若芯片、容量或面板不符，或已开启安全启动、Flash 加密、受限下载模式，停止使用本开发镜像。不要加 `--force` 或改写 eFuse。

### 备份主控 Flash

备份文件可能包含账号、Wi-Fi 及校准数据，请保存在个人目录，不要上传。使用 ROM 读取整片 Flash 较慢。若读取失败或分区表校验不通过，先查明原因，暂缓写入。

```sh
umask 077
BACKUP="$HOME/metalio-470-$(date +%Y%m%d-%H%M%S).bin"
python -m esptool --chip esp32s31 -p "$PORT" -b 460800 --no-stub read-flash --flash-size 16MB 0 0x1000000 "$BACKUP"
shasum -a 256 "$BACKUP"
python - "$BACKUP" <<'PY'
from pathlib import Path
import sys
image = Path(sys.argv[1]).read_bytes()
table = Path("build/470-reader/partition_table/partition-table.bin").read_bytes()
if len(image) != 16 * 1024 * 1024 or not table or image[0x8000:0x8000 + len(table)] != table:
    raise SystemExit("STOP — check the backup and the device partition layout")
print("Backup size and partition table match")
PY
```

### 写入阅读版并看日志

确认上一步通过再执行。先关闭占用串口的监视器。进入阅读版构建目录可直接使用本次构建的文件，避免默认配置覆盖阅读版。使用独立压缩包时先解压，进入含 `flash_args` 的目录，执行 `shasum -a 256 -c SHA256SUMS` 后使用相同的写入命令，省略下面的 `cd`。

```sh
cd build/470-reader
python -m esptool --chip esp32s31 -p "$PORT" -b 460800 --before default-reset --after hard-reset --no-stub write-flash @flash_args
```

按 [esptool 命令说明](https://docs.espressif.com/projects/esptool/en/latest/esp32s31/esptool/basic-commands.html)，本次使用六个地址分别写入引导程序、分区表、OTA 初始数据、应用、资源和字库。会重设 OTA 启动选择。此布局下写入范围不含 NVS，无须执行 `erase-flash`。不要把应用单独写到地址 0。若串口传输不稳定，可把波特率降为 115200。确认写入和校验成功，再查看日志。USB 重新枚举时先更新 `PORT`。

```sh
python -m serial.tools.miniterm "$PORT" 115200
```

用 Ctrl+] 退出监视。若需退回原厂功能版，确认硬件和分区仍匹配并关闭监视器，从仓库根目录进入 `build/470` 后执行同一条 `write-flash @flash_args` 命令。它只恢复原厂功能版，不恢复出厂时的数据或独立外设固件。若已登录，建议在切回前退出微信读书，避免 NVS 中遗留会话。

## 上板检查

首次启动先检查校准读取、前光、触控和翻页键，再验证旧配置导入、Wi-Fi 连接、SD 卡图书和 EPUB 图片、横竖屏菜单、自动翻页、待机唤醒及关机。确认老化测试仍能显示 SD 卡预览，固件不会请求音频或等待蜂窝模块。测量稳定待机电流和联网阅读的最小剩余堆。

在阅读版上用测试账号扫码。断电重启后应自动恢复书架。在有网时打开两本书的目录，等待同步完成后关闭热点，再重启确认这两份目录和已加载封面可用。未打开过的书应提示缺少缓存。重新联网刷新，测试扫码时退出、同步中断、无卡浏览和切换账号。最后退出登录并重启，应回到扫码入口。串口筛选 `WeRead` 日志中的 `stack_free`、`heap_internal` 和 `largest_psram`，在大书架、长目录和封面翻页时记录余量。

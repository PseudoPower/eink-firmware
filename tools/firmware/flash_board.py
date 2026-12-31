#!/usr/bin/env python3
"""One-click flash helper for EInk-Reader boards (app-only, app+assets, or full flash).

Automatically locates the ESP-IDF 6.1 Python environment and parses
`build/<board>/flasher_args.json` so no manual `export.sh` or hardcoded
offsets are needed.

Examples:
    ./tools/firmware/flash_board.py                        # 470-reader-single, app only
    ./tools/firmware/flash_board.py app                    # 470-reader-single, app only
    ./tools/firmware/flash_board.py update                 # 470-reader-single, app + resources + font
    ./tools/firmware/flash_board.py full                   # 470-reader-single, full flash
    ./tools/firmware/flash_board.py 470-reader full        # 470-reader dual-slot, full flash
    ./tools/firmware/flash_board.py 397-reader app         # 397-reader, app only
    ./tools/firmware/flash_board.py full --build --monitor # build -> full flash -> serial monitor
"""

from __future__ import annotations

import argparse
import glob
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_BOARD = "470-reader-single"
DEFAULT_MODE = "app"
DEFAULT_BAUD = 460800
VALID_MODES = ("app", "update", "full")

MODE_ROLES: dict[str, tuple[str, ...]] = {
    "app": ("app",),
    "update": ("app", "resources", "font_data"),
    "full": ("bootloader", "partition-table", "otadata", "app", "resources", "font_data"),
}


def find_idf_paths() -> tuple[Path | None, Path | None, Path]:
    """Locate (idf_path, idf_tools_path, python_exe) without requiring export.sh."""
    home = Path.home()
    idf_path_env = os.environ.get("IDF_PATH")
    idf_path = Path(idf_path_env) if idf_path_env else (home / "esp/v6.1")
    if not (idf_path / "export.sh").is_file():
        idf_path = None

    tools_env = os.environ.get("IDF_TOOLS_PATH")
    idf_tools = Path(tools_env) if tools_env else (home / "esp/tools-6.1")
    if not idf_tools.is_dir():
        idf_tools = None

    candidates: list[Path] = []
    if py_env := os.environ.get("IDF_PYTHON_ENV_PATH"):
        candidates.append(Path(py_env) / "bin/python")
    if idf_tools is not None:
        candidates.extend(sorted((idf_tools / "python_env").glob("idf*_env/bin/python"), reverse=True))
    candidates.append(Path(sys.executable))

    for py in candidates:
        if py.is_file() and os.access(py, os.X_OK):
            probe = subprocess.run(
                [str(py), "-c", "import esptool"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if probe.returncode == 0:
                return idf_path, idf_tools, py

    raise SystemExit(
        "未找到可用 esptool 的 Python 环境；请检查 ~/esp/tools-6.1 或先激活 ESP-IDF 6.1。"
    )


def detect_port(explicit: str | None) -> str:
    """Use explicit port or auto-detect a single connected USB serial port."""
    if explicit:
        return explicit

    patterns = (
        "/dev/cu.usbmodem*",
        "/dev/cu.usbserial*",
        "/dev/cu.wchusbserial*",
        "/dev/cu.SLAB_USBtoUART*",
        "/dev/ttyACM*",
        "/dev/ttyUSB*",
    )
    found: list[str] = []
    for pat in patterns:
        for dev in sorted(glob.glob(pat)):
            if dev not in found:
                found.append(dev)

    if len(found) == 1:
        return found[0]
    if len(found) > 1:
        listing = "\n  ".join(found)
        raise SystemExit(f"检测到多个串口设备，请用 -p 指定其中一个：\n  {listing}")
    raise SystemExit("未检测到 USB 串口设备；请插上开发板，或通过 -p /dev/cu.usbmodemXXX 指定串口。")


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="一键烧录 EInk-Reader 固件（支持 app / update / full 模式）",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "模式说明:\n"
            "  app     仅烧录 App 分区（最快，保留 NVS / Wi-Fi / 微信登录态 / ROM 字体）\n"
            "  update  烧录 App + resources + font_data（更新菜单字库与图标，保留 NVS / ROM 字体）\n"
            "  full    全量烧录（bootloader + 分区表 + otadata + App + resources + font_data）\n\n"
            "快捷示例:\n"
            "  ./tools/firmware/flash_board.py app\n"
            "  ./tools/firmware/flash_board.py update\n"
            "  ./tools/firmware/flash_board.py full\n"
            "  ./tools/firmware/flash_board.py 470-reader full\n"
            "  ./tools/firmware/flash_board.py 470-reader-single app -p /dev/cu.usbmodem101\n"
        ),
    )
    parser.add_argument(
        "target",
        nargs="*",
        help="可选：[board] [mode]，默认 board=470-reader-single, mode=app；也可只写 mode（app/update/full）",
    )
    parser.add_argument("-p", "--port", default=None, help="串口设备（默认自动探测 /dev/cu.usbmodem*）")
    parser.add_argument("-b", "--baud", type=int, default=DEFAULT_BAUD, help=f"波特率（默认 {DEFAULT_BAUD}）")
    parser.add_argument("--build-dir", type=Path, default=None, help="自定义构建目录（默认 build/<board>）")
    parser.add_argument("--build", action="store_true", help="烧录前先调用 build_board.py 编译固件")
    parser.add_argument("--monitor", action="store_true", help="烧录完成后立即打开 idf.py monitor")
    parser.add_argument("--dry-run", action="store_true", help="仅打印烧录清单与命令，不实际写入芯片")

    ns = parser.parse_args(argv)
    board = DEFAULT_BOARD
    mode = DEFAULT_MODE
    if len(ns.target) == 1:
        if ns.target[0] in VALID_MODES:
            mode = ns.target[0]
        else:
            board = ns.target[0]
    elif len(ns.target) == 2:
        if ns.target[0] in VALID_MODES and ns.target[1] not in VALID_MODES:
            mode, board = ns.target[0], ns.target[1]
        else:
            board, mode = ns.target[0], ns.target[1]
    elif len(ns.target) > 2:
        parser.error("位置参数过多，最多接受 [board] [mode]")

    if mode not in VALID_MODES:
        parser.error(f"不支持的模式 '{mode}'，可选：{', '.join(VALID_MODES)}")

    ns.board = board
    ns.mode = mode
    return ns


def run_idf_command(idf_path: Path | None, idf_tools: Path | None, py: Path, inner_cmd: str) -> None:
    if idf_path is None:
        raise SystemExit("未找到 ESP-IDF 6.1 目录（~/esp/v6.1），请先设置 IDF_PATH。")
    env = os.environ.copy()
    env["PATH"] = f"{py.parent}:{env.get('PATH', '')}"
    if idf_tools is not None:
        env["IDF_TOOLS_PATH"] = str(idf_tools)
    full_cmd = f"source {shlex.quote(str(idf_path / 'export.sh'))} >/dev/null && {inner_cmd}"
    subprocess.run(["zsh", "-c", full_cmd], cwd=ROOT, env=env, check=True)


def build_flash_entries(build_dir: Path, args_json: dict, mode: str) -> list[tuple[str, str, Path]]:
    entries: list[tuple[str, str, Path]] = []
    seen_offsets: set[str] = set()
    for role in MODE_ROLES[mode]:
        meta = args_json.get(role)
        if not isinstance(meta, dict):
            continue
        offset = str(meta["offset"])
        rel_file = str(meta["file"])
        img_path = (build_dir / rel_file).resolve()
        if not img_path.is_file() or img_path.stat().st_size == 0:
            raise SystemExit(f"缺少或空的烧录镜像 ({role}): {img_path}\n可加 --build 先编译。")
        entries.append((role, offset, img_path))
        seen_offsets.add(offset)

    if mode == "full":
        for offset, rel_file in args_json.get("flash_files", {}).items():
            if offset in seen_offsets:
                continue
            img_path = (build_dir / rel_file).resolve()
            if not img_path.is_file() or img_path.stat().st_size == 0:
                raise SystemExit(f"缺少或空的烧录镜像 ({offset}): {img_path}")
            entries.append(("extra", str(offset), img_path))

    if not entries:
        raise SystemExit(f"在 {build_dir / 'flasher_args.json'} 中未找到模式 '{mode}' 对应的烧录镜像。")
    return entries


def main(argv: list[str] | None = None) -> int:
    ns = parse_args(sys.argv[1:] if argv is None else argv)
    idf_path, idf_tools, py = find_idf_paths()

    build_dir = ns.build_dir.resolve() if ns.build_dir else (ROOT / "build" / ns.board)

    if ns.build:
        build_cmd = f"python3 tools/firmware/build_board.py {shlex.quote(ns.board)}"
        if ns.build_dir:
            build_cmd += f" --build-dir {shlex.quote(str(build_dir))}"
        print(f"==> 编译固件: {ns.board}")
        if ns.dry_run:
            print(f"  [dry-run] {build_cmd}")
        else:
            run_idf_command(idf_path, idf_tools, py, build_cmd)

    flasher_json = build_dir / "flasher_args.json"
    if not flasher_json.is_file():
        raise SystemExit(f"未找到 {flasher_json}；请先编译该板型，或加上 --build 参数。")

    args_json = json.loads(flasher_json.read_text(encoding="utf-8"))
    extra = args_json.get("extra_esptool_args", {})
    chip = str(extra.get("chip", "esp32s31"))
    before = str(extra.get("before", "default-reset"))
    after = str(extra.get("after", "hard-reset"))
    use_stub = bool(extra.get("stub", True))
    write_args = [str(a) for a in args_json.get("write_flash_args", [])]

    entries = build_flash_entries(build_dir, args_json, ns.mode)
    port = ns.port if (ns.dry_run and ns.port) else (
        "<AUTO_PORT>" if ns.dry_run else detect_port(ns.port)
    )

    cmd: list[str] = [
        str(py),
        "-m",
        "esptool",
        "--chip",
        chip,
        "-p",
        port,
        "-b",
        str(ns.baud),
        "--before",
        before,
        "--after",
        after,
    ]
    if not use_stub:
        cmd.append("--no-stub")
    cmd.append("write-flash")
    cmd.extend(write_args)
    for _, offset, img_path in entries:
        cmd.extend([offset, str(img_path)])

    print(f"==> 烧录目标: board={ns.board}  mode={ns.mode}  chip={chip}  port={port}  baud={ns.baud}")
    for role, offset, img_path in entries:
        size_kib = img_path.stat().st_size / 1024.0
        try:
            shown = str(img_path.relative_to(ROOT))
        except ValueError:
            shown = str(img_path)
        print(f"    {role:16s} {offset:10s} {size_kib:8.1f} KiB  {shown}")

    if ns.dry_run:
        print("==> [dry-run] 命令:")
        print("   ", " ".join(shlex.quote(c) for c in cmd))
        return 0

    subprocess.run(cmd, cwd=build_dir, check=True)
    print("==> 烧录完成！")

    if ns.monitor:
        mon_cmd = (
            f"idf.py -C {shlex.quote(str(ROOT))} -B {shlex.quote(str(build_dir))} "
            f"-p {shlex.quote(port)} monitor"
        )
        print(f"==> 打开串口监视器 ({port})...")
        run_idf_command(idf_path, idf_tools, py, mon_cmd)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

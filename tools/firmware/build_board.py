#!/usr/bin/env python3
"""Build a board in an isolated build/configuration directory."""

import argparse
import os
import re
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
ALIASES = {"470": "metalio-e-ink4-plus", "397": "metalio-e-ink-4", "397-lite": "metalio-e-ink4-lite"}


def board_target(defaults):
    match = re.search(r'^CONFIG_IDF_TARGET="([a-z0-9]+)"$',
                      defaults.read_text(encoding="utf-8"), re.MULTILINE)
    if not match:
        raise ValueError("Board defaults must declare CONFIG_IDF_TARGET")
    return match.group(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", help="470-reader-single, 470-reader-linkui, 470-reader, 470, 397-reader, 397, 397-lite, or a board directory name; append -global for Global")
    parser.add_argument("action", choices=["build", "reconfigure", "menuconfig"], nargs="?", default="build")
    parser.add_argument("--build-dir", type=Path)
    args = parser.parse_args()
    idf = os.environ.get("IDF_PATH")
    if not idf or not (Path(idf) / "tools/idf.py").is_file():
        parser.error("Activate ESP-IDF 6.1 before running this command")
    international = args.board.endswith("-global")
    linkui = args.board == "470-reader-linkui"
    single = args.board == "470-reader-single"
    reader_397 = args.board == "397-reader"
    reader = linkui or single or args.board == "470-reader" or reader_397
    name = "397" if reader_397 else ("470" if reader else (args.board[:-7] if international else args.board))
    directory = ALIASES.get(name, name)
    if not re.fullmatch(r"[a-z0-9][a-z0-9-]*", directory):
        parser.error("Invalid board directory name")
    board_dir = ROOT / "main/boards" / directory
    try:
        target = board_target(board_dir / "sdkconfig.defaults")
    except (OSError, ValueError) as error:
        parser.error(str(error))
    build = (args.build_dir or ROOT / "build" / args.board).resolve()
    defaults = [ROOT / "sdkconfig.defaults", board_dir / "sdkconfig.defaults"]
    build.mkdir(parents=True, exist_ok=True)
    marker = build / "board-profile.txt"
    if marker.exists() and marker.read_text(encoding="utf-8").strip() != args.board:
        parser.error("Build directory belongs to another board; choose a separate directory")
    config = build / "sdkconfig"
    selection = "CONFIG_BOARD_TYPE_" + directory.replace("-", "_").upper()
    choices = re.findall(r"^\s*config (BOARD_TYPE_\w+)",
                         (ROOT / "main/Kconfig.projbuild").read_text(encoding="utf-8"), re.MULTILINE)
    choices = [choice for choice in choices if not choice.endswith("_GLOBAL")]
    if selection.removeprefix("CONFIG_") not in choices:
        parser.error("Board/product selection is not registered in Kconfig.projbuild")
    if config.exists() and not any(key + "=y" in config.read_text(encoding="utf-8").splitlines()
                                   for key in (selection, selection + "_GLOBAL")):
        parser.error("Existing sdkconfig selects a different board or product variant")
    if not marker.exists():
        marker.write_text(args.board + "\n", encoding="utf-8")
    selected_defaults = build / "board-selection.defaults"
    selected_text = "".join("CONFIG_" + choice + "=y\n" if "CONFIG_" + choice == selection
                            else "# CONFIG_" + choice + " is not set\n" for choice in choices)
    selected_text += ("CONFIG_PRODUCT_GLOBAL=y\n# CONFIG_PRODUCT_DOMESTIC is not set\n" if international
                      else "CONFIG_PRODUCT_DOMESTIC=y\n# CONFIG_PRODUCT_GLOBAL is not set\n")
    if reader:
        selected_text += "CONFIG_METALIO_READER=y\nCONFIG_WR_WITH_IKB=y\n# CONFIG_BT_ENABLED is not set\n"
    else:
        selected_text += "# CONFIG_METALIO_READER is not set\n"
    if linkui:
        selected_text += (
            "CONFIG_METALIO_LINKUI=y\n"
            "# CONFIG_METALIO_SINGLE_SLOT is not set\n"
            'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/470-linkui.csv"\n'
            "CONFIG_NVS_BDL_STACK=y\n"
            "# CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE is not set\n"
            "# CONFIG_ESP_WIFI_NVS_ENABLED is not set\n"
            "# CONFIG_WIFI_RMT_NVS_ENABLED is not set\n"
            "# CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH is not set\n"
            "CONFIG_ESP_COREDUMP_ENABLE_TO_NONE=y\n"
        )
    elif single:
        selected_text += (
            "# CONFIG_METALIO_LINKUI is not set\n"
            "CONFIG_METALIO_SINGLE_SLOT=y\n"
            'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/470-single.csv"\n'
        )
    else:
        selected_text += "# CONFIG_METALIO_LINKUI is not set\n# CONFIG_METALIO_SINGLE_SLOT is not set\n"
    if not selected_defaults.exists() or selected_defaults.read_text(encoding="utf-8") != selected_text:
        selected_defaults.write_text(selected_text, encoding="utf-8")
    defaults.append(selected_defaults)
    command = [sys.executable, str(Path(idf) / "tools/idf.py"), "-B", str(build),
               "-D", "IDF_TARGET=" + target,
               "-D", "METALIO_WEREAD=" + ("ON" if reader else "OFF"),
               "-D", "SDKCONFIG=" + str(build / "sdkconfig"),
               "-D", "SDKCONFIG_DEFAULTS=" + ";".join(str(p) for p in defaults), args.action]
    if linkui and args.action == "build":
        # IDF's standard success footer recommends overwriting the bootloader,
        # partition table and OTA data. Do not offer it for single-slot devices.
        with subprocess.Popen(command, cwd=ROOT, stdout=subprocess.PIPE, text=True) as proc:
            for line in proc.stdout:
                if "build complete. To flash, run:" in line:
                    break
                print(line, end="", flush=True)
            proc.communicate()
            result = proc.returncode
        if not result:
            print("LinkUI offline build complete. Run tools/firmware/verify_linkui.py before any device work.")
    else:
        result = subprocess.call(command, cwd=ROOT)
    if result == 0 and args.action == "build" and args.board in (
            "470", "470-reader", "470-reader-single", "470-reader-linkui", "397-reader"):
        # menuconfig and previously cached sdkconfig can override defaults.
        active = set(config.read_text().splitlines())
        if (("CONFIG_METALIO_LINKUI=y" in active) != linkui or
                ("CONFIG_METALIO_SINGLE_SLOT=y" in active) != single or
                ("CONFIG_METALIO_READER=y" in active) != reader or
                ("CONFIG_WR_WITH_IKB=y" in active) != reader or
                ("CONFIG_BT_ENABLED=y" in active) == reader or "CONFIG_PRODUCT_DOMESTIC=y" not in active):
            parser.error("Unexpected firmware configuration. Check sdkconfig or use a fresh --build-dir.")
    return result


if __name__ == "__main__":
    sys.exit(main())

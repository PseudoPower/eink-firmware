"""Invalidate generated esptool response files for the offline-only build."""

import json
from pathlib import Path
import sys


def disable(build):
    if (build / "board-profile.txt").read_text().strip() != "470-reader-linkui":
        raise ValueError("Use build_board.py with a dedicated 470-reader-linkui directory")
    # Preserve size, target and role metadata for offline verification.
    path = build / "flasher_args.json"
    args = json.loads(path.read_text())
    args["flash_files"] = {}
    args["write_flash_args"] = ["--linkui-offline-only"]
    path.write_text(json.dumps(args, indent=4) + "\n")
    for name in ("flash_args", "flash_project_args", "flash_app_args", "flash_bootloader_args",
                 "bootloader-flash_args", "app-flash_args", "partition-table-flash_args", "otadata-flash_args"):
        response = build / name
        if response.is_file():
            response.write_text("--linkui-offline-only\n")


if __name__ == "__main__":
    disable(Path(sys.argv[1]))

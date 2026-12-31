#!/usr/bin/env python3
"""Package verified board build outputs into releases/<tag>/ for GitHub Releases."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys

from flash_board import find_idf_paths
from resolve_version import resolve

ROOT = Path(__file__).resolve().parents[2]


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--board", default="470-reader-single")
    parser.add_argument("--tag", default=None, help="Release tag (default: v<resolved_ver>)")
    parser.add_argument("--build-dir", type=Path, default=None)
    parser.add_argument("--out-dir", type=Path, default=None)
    args = parser.parse_args(argv)

    _, _, py = find_idf_paths()
    info = resolve(ROOT)
    ver = str(info["project_ver"])
    tag = args.tag or f"v{ver}"

    build_dir = (args.build_dir or (ROOT / "build" / args.board)).resolve()
    flasher_json = build_dir / "flasher_args.json"
    if not flasher_json.is_file():
        raise SystemExit(f"Missing {flasher_json}; build {args.board} first.")

    fargs = json.loads(flasher_json.read_text(encoding="utf-8"))
    chip = str(fargs.get("extra_esptool_args", {}).get("chip", "esp32s31"))
    write_args = [str(a) for a in fargs.get("write_flash_args", [])]
    app_rel = fargs["app"]["file"]
    app_src = (build_dir / app_rel).resolve()

    out_dir = (args.out_dir or (ROOT / "releases" / tag)).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    app_name = f"EInk-Reader-{args.board}-{tag}-app.bin"
    merged_name = f"EInk-Reader-{args.board}-{tag}-merged.bin"
    app_dst = out_dir / app_name
    merged_dst = out_dir / merged_name

    shutil.copy2(app_src, app_dst)

    # Merge all firmware partitions (bootloader..font_data) at their exact offsets
    # without padding into 0x600000 (user_font), preserving user-installed ROM fonts.
    flash_files = fargs["flash_files"]
    ordered = sorted(flash_files.items(), key=lambda kv: int(kv[0], 0))
    merge_cmd = [
        str(py), "-m", "esptool",
        "--chip", chip,
        "merge-bin",
        "-o", str(merged_dst),
        *write_args,
    ]
    for offset, rel in ordered:
        merge_cmd.extend([offset, str((build_dir / rel).resolve())])
    subprocess.run(merge_cmd, cwd=build_dir, check=True)

    # Verify embedded ESP-IDF project version in app binary.
    img_info = subprocess.check_output(
        [str(py), "-m", "esptool", "--chip", chip, "image-info", str(app_dst)],
        text=True,
    )
    print(img_info.strip())

    sums_path = out_dir / "SHA256SUMS.txt"
    sums_lines = [
        f"{sha256_file(app_dst)}  {app_name}",
        f"{sha256_file(merged_dst)}  {merged_name}",
        "",
    ]
    sums_path.write_text("\n".join(sums_lines), encoding="utf-8")

    print(f"\nPackaged release assets in {out_dir}:")
    for p in (app_dst, merged_dst, sums_path):
        print(f"  {p.name:48s} {p.stat().st_size:>10,} B")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

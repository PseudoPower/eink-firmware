#!/usr/bin/env bash
# One-command git subtree split & standalone integrity verifier for components/eink_bsp/.
#
# Usage:
#   tools/firmware/split_eink_bsp.sh [--dry-run]
#       Splits committed HEAD history of components/eink_bsp via `git subtree split`,
#       exports via `git archive` to a temp dir, verifies standalone tree completeness,
#       scans for zero forbidden references, runs ./test_host/run_host_tests.sh (if present
#       in that commit), and cleans up without creating any git branch.
#
#   tools/firmware/split_eink_bsp.sh --verify-worktree
#       Copies the current working tree components/eink_bsp/ to a clean temp dir and runs
#       the full standalone completeness check, zero-forbidden-reference scan, and
#       ./test_host/run_host_tests.sh (ideal for pre-commit verification).
#
#   tools/firmware/split_eink_bsp.sh --branch <name>
#       Verifies the split commit of components/eink_bsp/ and creates/updates local branch
#       <name> ready for `git push <remote> <name>:main`.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
PREFIX="components/eink_bsp"
WORKTREE_BSP="${REPO_ROOT}/${PREFIX}"

MODE="dry-run"
BRANCH_NAME=""
ALLOW_DIRTY=0

usage() {
    cat <<'EOF'
Usage: split_eink_bsp.sh [--dry-run | --verify-worktree | --branch <name>] [--allow-dirty]

Options:
  --dry-run          (default) Run `git subtree split -P components/eink_bsp`, archive to a
                     temp dir, verify standalone tree & forbidden references, run host tests
                     if present in the split commit, and delete the temp dir (creates no branch).
  --verify-worktree  Copy current working tree components/eink_bsp/ to a clean temp dir and
                     run full standalone completeness checks + forbidden-reference scan +
                     ./test_host/run_host_tests.sh (pre-commit verification).
  --branch <name>    Verify the split commit and create/update local git branch <name> ready
                     for `git push <remote> <name>:main`.
  --allow-dirty      With --branch, allow splitting HEAD even if components/eink_bsp/ has
                     uncommitted changes.
  -h, --help         Show this help message.
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dry-run)
            MODE="dry-run"
            shift
            ;;
        --verify-worktree)
            MODE="verify-worktree"
            shift
            ;;
        --branch)
            [[ $# -ge 2 ]] || { echo "ERROR: --branch requires a branch name" >&2; exit 2; }
            MODE="branch"
            BRANCH_NAME="$2"
            shift 2
            ;;
        --allow-dirty)
            ALLOW_DIRTY=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/eink-bsp-split.XXXXXX")"
trap 'rm -rf "${TMP_DIR}"' EXIT

verify_standalone_tree() {
    local tree_dir="$1"
    local strict_packaging="$2" # "strict" (worktree/post-commit) or "head-dry-run"
    local label="$3"

    echo "==> Verifying standalone eink_bsp tree (${label})"

    # 1. Core files always required in every valid eink_bsp tree
    local core_files=(
        "CMakeLists.txt"
        "Kconfig"
        "src/bsp_defaults.c"
        "include/bsp_types.h"
        "include/bsp_profile.h"
        "include/bsp_display.h"
        "include/bsp_input.h"
        "include/bsp_power.h"
        "include/bsp_audio.h"
        "include/bsp_frontlight.h"
        "include/bsp_storage.h"
        "boards/metalio_eink4_plus/board.cmake"
        "boards/metalio_eink4_plus/board_profile.c"
        "boards/metalio_eink4_plus/sdkconfig.defaults"
        "boards/metalio_eink4/board.cmake"
        "boards/metalio_eink4/board_profile.c"
        "boards/metalio_eink4/sdkconfig.defaults"
        "boards/metalio_eink4_lite/board.cmake"
        "boards/metalio_eink4_lite/board_profile.c"
        "boards/metalio_eink4_lite/sdkconfig.defaults"
        "boards/generic_s3_spi_epd/board.cmake"
        "boards/generic_s3_spi_epd/board_profile.c"
        "boards/generic_s3_spi_epd/sdkconfig.defaults"
    )
    local f
    for f in "${core_files[@]}"; do
        if [[ ! -s "${tree_dir}/${f}" ]]; then
            echo "ERROR: missing or empty required file in standalone tree: ${f}" >&2
            return 1
        fi
    done

    # Verify exactly >= 7 bsp_*.h headers and >= 4 board.cmake manifests
    local hdr_count board_count
    hdr_count="$(find "${tree_dir}/include" -maxdepth 1 -name 'bsp_*.h' -type f | wc -l | tr -d ' ')"
    board_count="$(find "${tree_dir}/boards" -mindepth 2 -maxdepth 2 -name 'board.cmake' -type f | wc -l | tr -d ' ')"
    if [[ "${hdr_count}" -lt 7 ]]; then
        echo "ERROR: expected at least 7 include/bsp_*.h headers, found ${hdr_count}" >&2
        return 1
    fi
    if [[ "${board_count}" -lt 4 ]]; then
        echo "ERROR: expected at least 4 boards/*/board.cmake manifests, found ${board_count}" >&2
        return 1
    fi

    # 2. Standalone repo packaging files (idf_component.yml, README.md, LICENSE, test_host/*)
    local pkg_files=(
        "idf_component.yml"
        "README.md"
        "LICENSE"
        "test_host/test_bsp_contract.c"
        "test_host/run_host_tests.sh"
    )
    local missing_committed=()
    for f in "${pkg_files[@]}"; do
        if [[ ! -s "${tree_dir}/${f}" ]]; then
            if [[ "${strict_packaging}" == "strict" ]]; then
                echo "ERROR: missing or empty standalone packaging file: ${f}" >&2
                return 1
            elif [[ -s "${WORKTREE_BSP}/${f}" ]]; then
                missing_committed+=("${f}")
            else
                echo "ERROR: standalone packaging file missing in both split commit and worktree: ${f}" >&2
                return 1
            fi
        fi
    done
    if [[ "${#missing_committed[@]}" -gt 0 ]]; then
        echo "NOTE  ${#missing_committed[@]} Wave 7.2 packaging file(s) exist in worktree but are not yet committed in HEAD:"
        printf '      - %s\n' "${missing_committed[@]}"
        echo "      Commit them before running --branch; use --verify-worktree for full pre-commit validation."
    fi

    # 3. Zero forbidden references & prohibited assets scan
    python3 - "${tree_dir}" <<'PY'
import os
from pathlib import Path
import re
import sys

root = Path(sys.argv[1]).resolve()
src_suffixes = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".hh", ".hxx"}
build_names = {"CMakeLists.txt", "Kconfig", "idf_component.yml"}
build_suffixes = {".cmake", ".lf", ".defaults"}

include_re = re.compile(r'^[\t ]*#[\t ]*include[\t ]+([^\n]+)', re.MULTILINE)
forbidden_code_re = re.compile(
    r'(?<![A-Za-z0-9_])main(?:/|\\)|'
    r'\b(?:lvgl|esp_lvgl|esp_lv_|CONFIG_METALIO_\w+|CONFIG_PRODUCT_\w+|'
    r'CONFIG_BOARD_TYPE_\w+|CONFIG_DISPLAY_BACKEND_\w+)\b|'
    r'ft6336u_v04_app\.bin',
    re.IGNORECASE,
)
forbidden_include_part_re = re.compile(
    r'^(?:main|external|lvgl|esp_lvgl|esp_lv_|ikb_|ibr_|weread|wr_|nvs|'
    r'esp_wifi|esp_http|esp_bt|nimble|esp_nimble)',
    re.IGNORECASE,
)
forbidden_cmake_dep_re = re.compile(
    r'\b(?:lvgl|lvgl__lvgl|esp_lvgl_port|esp_lvgl_adapter|nvs_flash|'
    r'esp_wifi|esp_http_client|esp_http_server|esp-wifi-connect|esp-ml307|'
    r'inkbook|ibreader|libweread|weread-app)\b'
)

def strip_c_comments(text: str) -> str:
    return re.sub(
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|/\*.*?\*/|//[^\n]*',
        lambda m: "\n" * m[0].count("\n") if m[0].startswith("/") else m[0],
        text,
        flags=re.DOTALL,
    )

def strip_hash_comments(text: str) -> str:
    return re.sub(
        r'"(?:\\.|[^"\\])*"|#[^\n]*',
        lambda m: "" if m[0].startswith("#") else m[0],
        text,
    )

errors = []
scanned_src = 0
scanned_build = 0

for dirpath, dirnames, filenames in os.walk(root):
    rel_dir = Path(dirpath).relative_to(root)
    for name in list(dirnames) + list(filenames):
        lower = name.lower()
        if lower == "ft6336u_v04_app.bin":
            errors.append(f"{(rel_dir / name).as_posix()}: forbidden proprietary touch binary")
        if "misans" in lower:
            errors.append(f"{(rel_dir / name).as_posix()}: forbidden MiSans asset")
    for fname in sorted(filenames):
        path = Path(dirpath) / fname
        rel = path.relative_to(root).as_posix()
        if path.suffix in src_suffixes:
            scanned_src += 1
            text = strip_c_comments(path.read_text(encoding="utf-8-sig", errors="replace"))
            for match in include_re.finditer(text):
                operand = match[1].strip()
                line = text.count("\n", 0, match.start()) + 1
                literal = re.fullmatch(r'([<"])([^>"\n]+)[>"]', operand)
                if not literal:
                    errors.append(f"{rel}:{line}: unsupported #include expression: {operand}")
                    continue
                quoted, inc_name = literal[1] == '"', literal[2].replace("\\", "/")
                parts = Path(inc_name).parts
                if quoted and ".." in parts:
                    resolved = (path.parent / inc_name).resolve()
                    if not resolved.is_relative_to(root):
                        errors.append(f"{rel}:{line}: relative include escapes standalone root: {inc_name}")
                if any(forbidden_include_part_re.match(part) for part in parts):
                    errors.append(f"{rel}:{line}: forbidden #include: {inc_name}")
            for match in forbidden_code_re.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                errors.append(f"{rel}:{line}: forbidden reference in source: {match[0]}")
        elif fname in build_names or path.suffix in build_suffixes:
            scanned_build += 1
            text = strip_hash_comments(path.read_text(encoding="utf-8-sig", errors="replace"))
            for match in forbidden_code_re.finditer(text):
                line = text.count("\n", 0, match.start()) + 1
                errors.append(f"{rel}:{line}: forbidden reference in build file: {match[0]}")
            if fname != "Kconfig":
                for match in forbidden_cmake_dep_re.finditer(text):
                    line = text.count("\n", 0, match.start()) + 1
                    errors.append(f"{rel}:{line}: forbidden dependency in build file: {match[0]}")

if errors:
    print("\n".join(errors), file=sys.stderr)
    sys.exit(1)

print(f"PASS  forbidden-reference scan clean ({scanned_src} C/C++/header files, {scanned_build} build/manifest files, 0 hits)")
PY

    echo "PASS  completeness check (${hdr_count} public headers, ${board_count} board manifests)"

    # 4. Run Host contract test suite inside the exported standalone tree (if present)
    if [[ -f "${tree_dir}/test_host/run_host_tests.sh" ]]; then
        chmod +x "${tree_dir}/test_host/run_host_tests.sh"
        bash "${tree_dir}/test_host/run_host_tests.sh"
    else
        echo "NOTE  test_host/run_host_tests.sh not present in this split commit (pending commit); skipped host run inside archive"
    fi
}

case "${MODE}" in
    verify-worktree)
        EXPORT_DIR="${TMP_DIR}/worktree-eink-bsp"
        mkdir -p "${EXPORT_DIR}"
        (cd "${WORKTREE_BSP}" && tar --exclude='.DS_Store' --exclude='__pycache__' -cf - .) | \
            (cd "${EXPORT_DIR}" && tar -xf -)
        verify_standalone_tree "${EXPORT_DIR}" "strict" "worktree copy"
        echo "PASS  split_eink_bsp.sh --verify-worktree succeeded"
        ;;

    dry-run)
        echo "==> Running git subtree split -P ${PREFIX} (dry-run; no branch created)"
        SPLIT_SHA="$(cd "${REPO_ROOT}" && git subtree split -P "${PREFIX}")"
        if [[ ! "${SPLIT_SHA}" =~ ^[0-9a-f]{40}$ ]]; then
            echo "ERROR: git subtree split returned unexpected commit SHA: '${SPLIT_SHA}'" >&2
            exit 1
        fi
        echo "INFO  split commit SHA: ${SPLIT_SHA}"
        EXPORT_DIR="${TMP_DIR}/archive-eink-bsp"
        mkdir -p "${EXPORT_DIR}"
        (cd "${REPO_ROOT}" && git archive "${SPLIT_SHA}") | tar -x -C "${EXPORT_DIR}"
        verify_standalone_tree "${EXPORT_DIR}" "head-dry-run" "git subtree split ${SPLIT_SHA:0:12}"
        echo "PASS  split_eink_bsp.sh --dry-run succeeded (0 branches created, temp dir cleaned)"
        ;;

    branch)
        if ! (cd "${REPO_ROOT}" && git check-ref-format --branch "${BRANCH_NAME}" >/dev/null 2>&1); then
            echo "ERROR: invalid git branch name: '${BRANCH_NAME}'" >&2
            exit 2
        fi
        if [[ "${ALLOW_DIRTY}" -eq 0 ]]; then
            DIRTY="$(cd "${REPO_ROOT}" && git status --porcelain -- "${PREFIX}")"
            if [[ -n "${DIRTY}" ]]; then
                echo "ERROR: ${PREFIX} has uncommitted changes; commit them first or pass --allow-dirty:" >&2
                printf '%s\n' "${DIRTY}" >&2
                exit 1
            fi
        fi
        echo "==> Running git subtree split -P ${PREFIX} for branch '${BRANCH_NAME}'"
        SPLIT_SHA="$(cd "${REPO_ROOT}" && git subtree split -P "${PREFIX}")"
        if [[ ! "${SPLIT_SHA}" =~ ^[0-9a-f]{40}$ ]]; then
            echo "ERROR: git subtree split returned unexpected commit SHA: '${SPLIT_SHA}'" >&2
            exit 1
        fi
        EXPORT_DIR="${TMP_DIR}/branch-eink-bsp"
        mkdir -p "${EXPORT_DIR}"
        (cd "${REPO_ROOT}" && git archive "${SPLIT_SHA}") | tar -x -C "${EXPORT_DIR}"
        STRICT_MODE="strict"
        if [[ "${ALLOW_DIRTY}" -eq 1 ]]; then
            STRICT_MODE="head-dry-run"
        fi
        verify_standalone_tree "${EXPORT_DIR}" "${STRICT_MODE}" "git subtree split ${SPLIT_SHA:0:12}"
        (cd "${REPO_ROOT}" && git branch -f "${BRANCH_NAME}" "${SPLIT_SHA}")
        echo "PASS  updated local branch '${BRANCH_NAME}' -> ${SPLIT_SHA}"
        echo "NEXT  push to a standalone repository when ready:"
        echo "      git push <remote> ${BRANCH_NAME}:main"
        ;;
esac

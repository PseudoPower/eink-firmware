#!/usr/bin/env bash
# Standalone Host C11 + C++20 contract test runner for eink_bsp.
# Runs cleanly without ESP-IDF (both inside eink-firmware and after git subtree split).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BSP_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
INCLUDE_DIR="${BSP_ROOT}/include"
DEFAULTS_SRC="${BSP_ROOT}/src/bsp_defaults.c"
TEST_SRC="${SCRIPT_DIR}/test_bsp_contract.c"

find_host_compiler() {
    local candidate resolved base lower
    for candidate in "$@"; do
        [[ -n "${candidate}" ]] || continue
        if [[ "${candidate}" == /* ]]; then
            resolved="${candidate}"
        else
            resolved="$(command -v "${candidate}" 2>/dev/null || true)"
        fi
        [[ -n "${resolved}" && -x "${resolved}" ]] || continue
        base="$(basename "${resolved}")"
        lower="$(printf '%s' "${base}" | tr '[:upper:]' '[:lower:]')"
        case "${lower}" in
            *esp*|*xtensa*|*riscv*|*arm-none*) continue ;;
        esac
        printf '%s\n' "${resolved}"
        return 0
    done
    return 1
}

HOST_CC="$(find_host_compiler "${HOST_CC:-}" /usr/bin/cc clang gcc cc)" || {
    echo "ERROR: native host C compiler not found" >&2
    exit 1
}
HOST_CXX="$(find_host_compiler "${HOST_CXX:-}" /usr/bin/c++ clang++ g++ c++)" || {
    echo "ERROR: native host C++ compiler not found" >&2
    exit 1
}

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/eink-bsp-host-test.XXXXXX")"
trap 'rm -rf "${TMP_DIR}"' EXIT

C11_FLAGS=(
    -std=c11 -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion
    -Wframe-larger-than=512 -U ESP_PLATFORM
    "-I${INCLUDE_DIR}"
)
CXX20_FLAGS=(
    -std=c++20 -Wall -Wextra -Werror
    -U ESP_PLATFORM
    "-I${INCLUDE_DIR}"
)
SAN_FLAGS=(
    -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1
)

echo "==> [1/3] Checking 8 public BSP headers in pure Host C11 and C++20 (-U ESP_PLATFORM)"
HEADERS=(
    bsp_types.h
    bsp_audio.h
    bsp_profile.h
    bsp_display.h
    bsp_input.h
    bsp_power.h
    bsp_frontlight.h
    bsp_storage.h
)

COMBINED_SNIPPET=""
for hdr in "${HEADERS[@]}"; do
    if [[ ! -f "${INCLUDE_DIR}/${hdr}" ]]; then
        echo "ERROR: missing required public header ${INCLUDE_DIR}/${hdr}" >&2
        exit 1
    fi
    printf '#include "%s"\n#include "%s"\n' "${hdr}" "${hdr}" | "${HOST_CC}" "${C11_FLAGS[@]}" -fsyntax-only -x c -
    printf '#include "%s"\n#include "%s"\n' "${hdr}" "${hdr}" | "${HOST_CXX}" "${CXX20_FLAGS[@]}" -fsyntax-only -x c++ -
    COMBINED_SNIPPET+="#include \"${hdr}\""$'\n'
done
printf '%s' "${COMBINED_SNIPPET}" | "${HOST_CC}" "${C11_FLAGS[@]}" -fsyntax-only -x c -
printf '%s' "${COMBINED_SNIPPET}" | "${HOST_CXX}" "${CXX20_FLAGS[@]}" -fsyntax-only -x c++ -
echo "PASS  ${#HEADERS[@]}/${#HEADERS[@]} public headers verified in pure C11 + C++20"

echo "==> [2/3] Checking production -O2 -Wframe-larger-than=512 stack budget"
"${HOST_CC}" "${C11_FLAGS[@]}" -O2 -c "${DEFAULTS_SRC}" -o "${TMP_DIR}/bsp_defaults_o2.o"
"${HOST_CC}" "${C11_FLAGS[@]}" -O2 -c "${TEST_SRC}" -o "${TMP_DIR}/test_bsp_contract_o2.o"

BOARDS=(
    "metalio_eink4_plus:metalio-eink4-plus"
    "metalio_eink4:metalio-eink4"
    "metalio_eink4_lite:metalio-eink4-lite"
    "generic_s3_spi_epd:generic-s3-spi-epd"
)

# Also discover any extra boards added under boards/*/board_profile.c.
for prof_path in "${BSP_ROOT}"/boards/*/board_profile.c; do
    [[ -f "${prof_path}" ]] || continue
    board_dir="$(basename "$(dirname "${prof_path}")")"
    seen=0
    for entry in "${BOARDS[@]}"; do
        if [[ "${entry%%:*}" == "${board_dir}" ]]; then
            seen=1
            break
        fi
    done
    if [[ "${seen}" -eq 0 ]]; then
        BOARDS+=("${board_dir}:")
    fi
done

for entry in "${BOARDS[@]}"; do
    board_dir="${entry%%:*}"
    prof_src="${BSP_ROOT}/boards/${board_dir}/board_profile.c"
    if [[ ! -f "${prof_src}" ]]; then
        echo "ERROR: missing board profile ${prof_src}" >&2
        exit 1
    fi
    "${HOST_CC}" "${C11_FLAGS[@]}" -O2 -c "${prof_src}" -o "${TMP_DIR}/profile_${board_dir}_o2.o"
done
echo "PASS  all ${#BOARDS[@]} board profiles + bsp_defaults.c + test_bsp_contract.c < 512 B/fn (-O2)"

echo "==> [3/3] Running ASan + UBSan Host contract tests across all ${#BOARDS[@]} board profiles"
for entry in "${BOARDS[@]}"; do
    board_dir="${entry%%:*}"
    expected_id="${entry#*:}"
    prof_src="${BSP_ROOT}/boards/${board_dir}/board_profile.c"
    exe="${TMP_DIR}/test_bsp_${board_dir}"
    extra_defs=()
    if [[ -n "${expected_id}" ]]; then
        extra_defs+=("-DEXPECTED_BOARD_ID=\"${expected_id}\"")
    fi
    "${HOST_CC}" "${C11_FLAGS[@]}" "${SAN_FLAGS[@]}" "${extra_defs[@]}" \
        "${TEST_SRC}" "${DEFAULTS_SRC}" "${prof_src}" -o "${exe}"
    "${exe}"
done

echo "PASS  eink_bsp standalone Host contract test suite (${#HEADERS[@]} headers, ${#BOARDS[@]} boards)"

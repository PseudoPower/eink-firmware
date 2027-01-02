# 板级、电源与存储直接编译 main/ 中的源码，不复制。只有界面、网络与在线升级不在其中。
set(_requires
    cartos esp32 esp32_eink esp32_usb_disk eink_bsp
    app_update driver efuse esp_adc esp_driver_gpio esp_driver_i2c esp_driver_ledc esp_driver_rmt
    esp_driver_sdmmc esp_driver_uart esp_driver_usb_serial_jtag esp_event esp_hw_support esp_lcd esp_mm
    esp_netif esp_partition esp_pm esp_psram esp_timer espcoredump fatfs freertos log nvs_flash sdmmc spi_flash)
# 无线网络与微信读书只在 470 上：397 的应用槽放不下。
idf_build_get_property(_bsp BSP_BOARD)
set(_network OFF)
set(_keys OFF) # 用户可以改按键
if(_bsp STREQUAL "metalio_eink4_plus")
    set(_network ON)
    set(_keys ON)
    list(APPEND _requires esp-wifi-connect esp_wifi libweread lwip)
endif()
if(CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_register(REQUIRES ${_requires})
    return()
endif()

set(_fw "${FW_ROOT}/main")
set(_shared
    boards/common/bus/flash_access.cc
    boards/common/display/frontlight.cc
    boards/common/haptics/vibration.cc
    boards/common/input/input.cc
    boards/common/monitor/system_monitor.cc
    boards/common/power/battery_gauge/battery_gauge.cc
    boards/common/power/cx25601n/charger_control.cc
    boards/common/power/power_hw.cc
    boards/common/sensor/sc7a20h/accelerometer.cc
    boards/common/storage/SdCardManager.cc
    boards/common/storage/nvs_access.cc
    boards/common/storage/sd_access.cc
    boards/common/storage/sd_directory_page.cc
    infra/diagnostics/firmware_memory.cc
    infra/network/time/ntp_server.cc
    infra/platform/picolibc_bufio_fix.c
    infra/platform/system_info.cc
    infra/storage/file_write.cc
    infra/storage/sd_file_commit.cc
    infra/storage/settings.cc
    infra/storage/storage_error.cc
    infra/tasks/task_create.cc
    infra/time/time_service.cc
    sysmgmt/power/policy/power_policy.cc
    sysmgmt/power/policy/power_policy_cpu.cc
    sysmgmt/power/policy/power_policy_standby_lp.cc
    sysmgmt/power/power_lifecycle.cc
    sysmgmt/runtime_hooks.cc
    sysmgmt/storage/rom_font.cc
    sysmgmt/system_control.cc
    sysmgmt/system_state.cc
    sysmgmt/tasks/task_executor.cc)
set(_includes
    boards/common/board boards/common/bus boards/common/display boards/common/haptics boards/common/input
    boards/common/input/buttons boards/common/io boards/common/monitor boards/common/power
    boards/common/power/battery_gauge boards/common/power/cx25601n boards/common/power/topology
    boards/common/rtc/pcf8563 boards/common/sensor/sc7a20h boards/common/storage
    infra/network/endpoints infra/network/http infra/network/time infra/storage
    sysmgmt sysmgmt/power/policy)
if(BSP_BOARD STREQUAL "metalio_eink4_plus")
    set(_board board_470.cc)
    set(_board_type metalio-e-ink4-plus)
    list(APPEND _shared
        boards/common/display/panel_calibration_storage.cc
        boards/common/input/buttons/io_expander/expander_button_input.cc
        boards/common/power/topology/eink4_plus_power_hw.cc
        boards/common/rtc/pcf8563/rtc_service.cc)
    list(APPEND _includes boards/common/input/buttons/io_expander boards/metalio-e-ink4-plus)
elseif(BSP_BOARD STREQUAL "metalio_eink4")
    set(_board board_397.cc)
    set(_board_type metalio-e-ink-4)
    list(APPEND _shared
        boards/common/input/buttons/button.cc
        boards/common/input/buttons/gpio/gpio_button_input.cc
        boards/common/power/topology/eink4_power_hw.cc)
    list(APPEND _includes boards/common/input/buttons/gpio boards/metalio-e-ink-4)
else()
    message(FATAL_ERROR "No start sequence for ${BSP_BOARD} here yet")
endif()
list(TRANSFORM _shared PREPEND "${_fw}/")
list(TRANSFORM _includes PREPEND "${_fw}/")

if(CONFIG_EINK_CARTOS_REMOTE)
    set(_remote remote.cc)
endif()
if(_network)
    set(_radio network.cc weread_net.cc)
else()
    set(_radio left_out/no_network.cc)
    set(_stubs left_out)
endif()
idf_component_register(
    SRCS ${_remote} ${_radio} app_main.cc ${_board} boot_slot.cc card_lending.cc embedded.S hooks.cc host.c left_out/left_out.cc ${_shared}
    INCLUDE_DIRS . ${_stubs} "${CMAKE_CURRENT_BINARY_DIR}/generated" "${_fw}" ${_includes}
    REQUIRES ${_requires})
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    BOARD_TYPE="${_board_type}" BOARD_NAME="${CMAKE_PROJECT_NAME}"
    # 何时休眠由 CartOS 的设置决定，电源策略自己的计时在此关闭（七天）。
    BOARD_IDLE_TO_STANDBY_SECONDS=604800
    HOST_NETWORK=$<BOOL:${_network}>
    HOST_KEYS=$<BOOL:${_keys}>)
if(_network)
    idf_component_get_property(_wifi_connect esp-wifi-connect COMPONENT_LIB)
    target_include_directories(${_wifi_connect} PRIVATE "${_fw}/boards/${_board_type}")
endif()
set_source_files_properties(host.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror;-Wshadow")

# 与 main/CMakeLists.txt 共用包装清单：所有文件与 NVS 操作都要能在待机前排空。
include("${FW_ROOT}/cmake/storage_wraps.cmake")
eink_apply_fatfs_wraps(${COMPONENT_LIB})
eink_apply_nvs_wraps(${COMPONENT_LIB})
if(CONFIG_LIBC_PICOLIBC)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=__bufio_put" "-Wl,--undefined=__wrap___bufio_put")
endif()
if(CONFIG_FATFS_CODEPAGE_936)
    idf_component_get_property(_fatfs_dir fatfs COMPONENT_DIR)
    set(_cp936 "${CMAKE_CURRENT_BINARY_DIR}/fatfs_cp936.c")
    add_custom_command(OUTPUT "${_cp936}"
        COMMAND ${PYTHON} "${FW_ROOT}/tools/firmware/generate_fatfs_cp936.py"
            --input "${_fatfs_dir}/src/ffunicode.c" --output "${_cp936}"
        DEPENDS "${FW_ROOT}/tools/firmware/generate_fatfs_cp936.py" "${_fatfs_dir}/src/ffunicode.c" VERBATIM)
    target_sources(${COMPONENT_LIB} PRIVATE "${_cp936}")
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=ff_uni2oem" "-Wl,--wrap=ff_oem2uni" "-Wl,--undefined=__wrap_ff_uni2oem")
endif()

# 界面字体：霞鹜臻楷（OFL）的子集。470 的应用槽要放下无线网络，只留符号和代码里出现的字，书名、正文、
# 网络名、拼音候选等其余的字由 user_font 分区中的字体显示；那里没有字体时，界面用 12 像素点阵字，正文缺字。
# 界面文字可能出现在下列任何目录，新增文件或改动文字都会重新生成字体；源字体没有的字使编译失败。
set(_font "${CMAKE_CURRENT_BINARY_DIR}/ui_font.ttf")
set(_font_source "${FW_ROOT}/tools/ttf-fonts/霞鹜臻楷.ttf")
set(_font_tool "${FW_ROOT}/tools/firmware/subset_ttf.py")
set(_font_set --preset gb2312)
set(_font_texts)
if(_network)
    foreach(_dir IN ITEMS "${CARTOS_DIR}/apps" "${CARTOS_DIR}/core" "${CARTOS_DIR}/hosts/common" "${CARTOS_DIR}/modules"
            "${CARTOS_DIR}/ports" "${CARTOS_DIR}/profiles" "${CARTOS_DIR}/runtime" "${CARTOS_DIR}/sdk"
            "${FW_ROOT}/external/libweread/libweread/src" "${CMAKE_CURRENT_LIST_DIR}")
        file(GLOB_RECURSE _found CONFIGURE_DEPENDS "${_dir}/*.c" "${_dir}/*.cc" "${_dir}/*.h" "${_dir}/*.json")
        list(APPEND _font_texts ${_found})
    endforeach()
    list(FILTER _font_texts EXCLUDE REGEX "/modules/ui_lvgl/(conf|font)/")
    set(_font_set --preset symbols --chars-from ${_font_texts})
endif()
add_custom_command(OUTPUT "${_font}"
    COMMAND ${PYTHON} "${_font_tool}" "${_font_source}" -o "${_font}" ${_font_set}
    DEPENDS "${_font_source}" "${_font_tool}" ${_font_texts} VERBATIM)

# 桌面是一个 .cart，由 CartOS 仓库的规则编译。
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(CARTOS_MANIFEST_GEN "${CARTOS_DIR}/tools/cart_manifest_gen.py")
include("${CARTOS_DIR}/cmake/CartosCart.cmake")
if(NOT CARTOS_RISCV_CC)
    message(FATAL_ERROR "Set CARTOS_RISCV_CC to riscv32-esp-elf-gcc")
endif()
cartos_add_cart(launcher_cart OUTPUT_NAME launcher ENTRY app_desktop
    MANIFEST "${CARTOS_DIR}/apps/launcher/launcher.json" SOURCES "${CARTOS_DIR}/apps/launcher/launcher.c")
get_target_property(_launcher launcher_cart CART_FILE)
set_source_files_properties(embedded.S PROPERTIES
    OBJECT_DEPENDS "${_font};${_launcher}"
    COMPILE_DEFINITIONS "FONT_FILE=\"${_font}\";LAUNCHER_FILE=\"${_launcher}\"")
add_custom_target(embedded_files DEPENDS "${_font}" "${_launcher}")
add_dependencies(embedded_files launcher_cart)
add_dependencies(${COMPONENT_LIB} embedded_files)

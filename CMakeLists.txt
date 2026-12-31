# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
cmake_minimum_required(VERSION 3.16)

set(PROJECT_VER "2.0.94")

add_compile_options(-Wno-missing-field-initializers)

if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_CURRENT_LIST_DIR}/sdkconfig")
endif()
get_filename_component(_board_sdkconfig "${SDKCONFIG}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")
set(_bsp_boards_dir "${CMAKE_CURRENT_LIST_DIR}/components/eink_bsp/boards")
# ESP-IDF 在加载 project.cmake 时选择芯片。首次默认构建从 BSP_BOARD 或 470 板级配置读取目标。
if(NOT IDF_TARGET AND NOT DEFINED ENV{IDF_TARGET} AND NOT EXISTS "${_board_sdkconfig}"
   AND NOT SDKCONFIG_DEFAULTS AND NOT DEFINED ENV{SDKCONFIG_DEFAULTS})
    if(DEFINED BSP_BOARD AND EXISTS "${_bsp_boards_dir}/${BSP_BOARD}/sdkconfig.defaults")
        set(SDKCONFIG_DEFAULTS "${_bsp_boards_dir}/${BSP_BOARD}/sdkconfig.defaults")
    else()
        set(SDKCONFIG_DEFAULTS "${_bsp_boards_dir}/metalio_eink4_plus/sdkconfig.defaults")
    endif()
endif()
# Component discovery precedes Kconfig. Only the reader build requires the submodule.
if(METALIO_WEREAD)
    foreach(_ext_comp IN ITEMS
        "${CMAKE_CURRENT_LIST_DIR}/external/inkbook"
        "${CMAKE_CURRENT_LIST_DIR}/external/ibreader"
        "${CMAKE_CURRENT_LIST_DIR}/external/libweread/libweread"
        "${CMAKE_CURRENT_LIST_DIR}/external/weread-app")
        if(NOT EXISTS "${_ext_comp}/CMakeLists.txt")
            message(FATAL_ERROR "Missing submodule ${_ext_comp}; initialize with git submodule update --init --recursive")
        endif()
        list(APPEND EXTRA_COMPONENT_DIRS "${_ext_comp}")
    endforeach()
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(_profile_defaults)
foreach(_profile IN LISTS SDKCONFIG_DEFAULTS)
    get_filename_component(_profile "${_profile}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")
    list(APPEND _profile_defaults "${_profile}")
endforeach()
set(_lite_selected FALSE)
if(DEFINED BSP_BOARD AND NOT "${BSP_BOARD}" STREQUAL "")
    set(_board_defaults_file "${_bsp_boards_dir}/${BSP_BOARD}/sdkconfig.defaults")
    if(NOT EXISTS "${_board_defaults_file}")
        message(FATAL_ERROR "Unknown BSP_BOARD='${BSP_BOARD}': missing ${_board_defaults_file}")
    endif()
    if(BSP_BOARD STREQUAL "metalio_eink4_lite")
        set(_lite_selected TRUE)
    endif()
elseif(IDF_TARGET STREQUAL "esp32s3")
    # 首次构建按显式配置选板，只有公共配置时从已有 sdkconfig 恢复选择。
    set(_board_defaults_file "${_bsp_boards_dir}/metalio_eink4/sdkconfig.defaults")
    set(_lite_defaults "${_bsp_boards_dir}/metalio_eink4_lite/sdkconfig.defaults")
    if(_lite_defaults IN_LIST _profile_defaults)
        set(_lite_selected TRUE)
    elseif(NOT _board_defaults_file IN_LIST _profile_defaults AND EXISTS "${_board_sdkconfig}")
        file(STRINGS "${_board_sdkconfig}" _lite_selected REGEX "^CONFIG_(BOARD_TYPE_METALIO_E_INK4_LITE|BSP_BOARD_METALIO_EINK4_LITE)=y$")
    endif()
    if(_lite_selected)
        set(_board_defaults_file "${_lite_defaults}")
    endif()
elseif(IDF_TARGET STREQUAL "esp32s31")
    set(_board_defaults_file "${_bsp_boards_dir}/metalio_eink4_plus/sdkconfig.defaults")
else()
    message(FATAL_ERROR "Unsupported hardware target: ${IDF_TARGET}")
endif()
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults" "${_board_defaults_file}" ${_profile_defaults})
list(REMOVE_DUPLICATES SDKCONFIG_DEFAULTS)
set(_board_defaults)
foreach(_defaults IN LISTS SDKCONFIG_DEFAULTS)
    get_filename_component(_defaults "${_defaults}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")
    list(APPEND _board_defaults "${_defaults}")
    if(EXISTS "${_defaults}.${IDF_TARGET}")
        list(APPEND _board_defaults "${_defaults}.${IDF_TARGET}")
    endif()
endforeach()
set(_board_sync "${CMAKE_CURRENT_LIST_DIR}/tools/firmware/sync_board_config.py")
set(_board_state "${CMAKE_BINARY_DIR}/board-config-state.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_board_defaults} "${_board_sync}")
execute_process(COMMAND "${PYTHON}" "${_board_sync}" sync
    --config "${_board_sdkconfig}" --state "${_board_state}" ${_board_defaults}
    COMMAND_ERROR_IS_FATAL ANY)
if(DEFINED BSP_BOARD AND NOT "${BSP_BOARD}" STREQUAL ""
   AND NOT BSP_BOARD STREQUAL "metalio_eink4"
   AND NOT BSP_BOARD STREQUAL "metalio_eink4_lite"
   AND NOT BSP_BOARD STREQUAL "metalio_eink4_plus")
    string(REPLACE "_" "-" _generic_project_name "${BSP_BOARD}")
    project(${_generic_project_name})
elseif(IDF_TARGET STREQUAL "esp32s3")
    if(_lite_selected)
        project(Metalio-E-Ink4-Lite)
    else()
        project(Metalio-E-Ink4)
    endif()
else()
    project(Metalio-E-Ink4-Plus)
endif()
# 记录 SDK 处理依赖和取值范围后的配置，未变化时下次不重写文件。
execute_process(COMMAND "${PYTHON}" "${_board_sync}" record
    --config "${_board_sdkconfig}" --state "${_board_state}" ${_board_defaults}
    COMMAND_ERROR_IS_FATAL ANY)

# 各板共用 main、FreeType、LVGL 与 PNG 的跨文件优化，其他库保持原编译策略。
idf_component_get_property(_main_lib main COMPONENT_LIB)
if(METALIO_WEREAD AND CONFIG_METALIO_READER)
    foreach(_wr_ext_comp IN ITEMS inkbook ibreader libweread weread-app)
        idf_component_get_property(_wr_ext_lib ${_wr_ext_comp} COMPONENT_LIB)
        target_compile_options(${_wr_ext_lib} PRIVATE -Wno-error=maybe-uninitialized)
    endforeach()
    target_link_libraries(${_main_lib} PRIVATE idf::inkbook idf::ibreader idf::libweread idf::weread-app)
elseif(METALIO_WEREAD OR CONFIG_METALIO_READER)
    message(FATAL_ERROR "Use tools/firmware/build_board.py with a matching stock or -reader profile")
endif()
set_property(TARGET ${_main_lib} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
set_property(TARGET freetype PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
idf_component_get_property(_lvgl_lto_lib lvgl__lvgl COMPONENT_LIB)
idf_component_get_property(_lvgl_lto_dir lvgl__lvgl COMPONENT_DIR)
set_property(TARGET ${_lvgl_lto_lib} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
# 保留链接器包装边界，避免库内调用被 LTO 直接绑定到原实现。
set_property(SOURCE
    "${_lvgl_lto_dir}/src/stdlib/clib/lv_mem_core_clib.c"
    "${_lvgl_lto_dir}/src/misc/lv_async.c"
    TARGET_DIRECTORY ${_lvgl_lto_lib} APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
set_property(TARGET png_static PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
idf_component_get_property(_png_lto_dir espressif__libpng COMPONENT_DIR)
set_property(SOURCE "${_png_lto_dir}/libpng/png.c"
    TARGET_DIRECTORY png_static APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
idf_build_get_property(_app_elf EXECUTABLE)
get_target_property(_app_link_options ${_app_elf} LINK_OPTIONS)
list(REMOVE_ITEM _app_link_options "-fno-lto")
set_property(TARGET ${_app_elf} PROPERTY LINK_OPTIONS "${_app_link_options}")
set_property(TARGET ${_app_elf} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
if(CMAKE_HOST_WIN32 AND IDF_TARGET STREQUAL "esp32s31" AND CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "15.2.0")
    # Windows 版 RISC-V GCC 15.2.0 在默认 LTO 分片下可能于 RTL 输出阶段崩溃。
    target_link_options(${_app_elf} PRIVATE "--param=lto-partitions=48")
endif()

# 随 app 一并烧录 fontpack 到 font_data（替换 epd_font24）
set(FONTPACK_FILE "${XINGZHI_BOARD_FONT_FILE}")
if(CONFIG_METALIO_LINKUI)
    if(NOT CONFIG_PARTITION_TABLE_FILENAME STREQUAL "partitions/470-linkui.csv"
       OR NOT CONFIG_NVS_BDL_STACK OR CONFIG_ESP_COREDUMP_ENABLE
       OR CONFIG_ESP_WIFI_NVS_ENABLED OR CONFIG_WIFI_RMT_NVS_ENABLED
       OR CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE)
        message(FATAL_ERROR "Unsafe LinkUI profile. Use a fresh 470-reader-linkui build directory.")
    endif()
    # A normal IDF flash would overwrite the stock bootloader and OTA selection.
    add_custom_target(linkui_no_flash
        COMMAND ${CMAKE_COMMAND} -E echo "LinkUI: disabled. Verify the app offline first."
        COMMAND ${CMAKE_COMMAND} -E false)
    foreach(t flash app-flash partition-table-flash partition_table-flash bootloader-flash otadata-flash erase-flash
              encrypted-flash encrypted-app-flash erase-otadata)
        if(TARGET ${t})
            add_dependencies(${t} linkui_no_flash)
        endif()
    endforeach()
    add_custom_target(linkui_offline ALL
        COMMAND "${PYTHON}" "${PROJECT_SOURCE_DIR}/tools/firmware/linkui_offline.py" "${CMAKE_BINARY_DIR}"
        DEPENDS gen_project_binary app_check_size partition_table_bin
        VERBATIM)
elseif(CONFIG_METALIO_SINGLE_SLOT)
    set(SINGLE_FONTPACK_FILE "${CMAKE_BINARY_DIR}/font_single.fontpack")
    if(EXISTS "${FONTPACK_FILE}")
        execute_process(
            COMMAND "${PYTHON}" "${PROJECT_SOURCE_DIR}/tools/firmware/single_fontpack.py"
                "${PROJECT_SOURCE_DIR}" "${FONTPACK_FILE}" "${SINGLE_FONTPACK_FILE}"
            RESULT_VARIABLE _single_fp_rc
        )
        if(NOT _single_fp_rc EQUAL 0)
            message(FATAL_ERROR "Failed to generate single-slot fontpack")
        endif()
        add_custom_target(single_fontpack ALL
            COMMAND "${PYTHON}" "${PROJECT_SOURCE_DIR}/tools/firmware/single_fontpack.py"
                "${PROJECT_SOURCE_DIR}" "${FONTPACK_FILE}" "${SINGLE_FONTPACK_FILE}"
            VERBATIM)
        esptool_py_flash_to_partition(flash font_data "${SINGLE_FONTPACK_FILE}")
        message(STATUS "font_data flash (single-slot trimmed): ${SINGLE_FONTPACK_FILE}")
    else()
        message(WARNING "main/assets/fonts/font.fontpack missing — font_data will not be flashed")
    endif()
elseif(EXISTS "${FONTPACK_FILE}")
    esptool_py_flash_to_partition(flash font_data "${FONTPACK_FILE}")
    message(STATUS "font_data flash: ${FONTPACK_FILE}")
else()
    message(WARNING "main/assets/fonts/font.fontpack missing — font_data will not be flashed")
endif()

if(CONFIG_DISPLAY_BACKEND_SSD1677)
    if(TARGET idf::espressif__usb_host_uvc)
        set(_uvc_fix "${PROJECT_SOURCE_DIR}/patches/usb_host_uvc")
        idf_component_get_property(_uvc_dir espressif__usb_host_uvc COMPONENT_DIR)
        configure_file("${_uvc_fix}/uvc_descriptor_parsing.c" "${_uvc_dir}/uvc_descriptor_parsing.c" COPYONLY)
        configure_file("${_uvc_fix}/uvc_idf_version_priv.h" "${_uvc_dir}/private_include/uvc_idf_version_priv.h" COPYONLY)
    endif()
    get_filename_component(_asset_name "${XINGZHI_BOARD_ASSET_DIR}" NAME)
    add_custom_target(attach_ota_resources ALL
        COMMAND ${PYTHON} "${PROJECT_SOURCE_DIR}/tools/assets/attach_upgrade_resources.py"
            --app "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
            --resources "${CMAKE_BINARY_DIR}/mmap_build/${_asset_name}/resources/resources.bin"
        VERBATIM)
    add_dependencies(attach_ota_resources gen_project_binary app_check_size assets_resources_bin)
    if(TARGET flash)
        add_dependencies(flash attach_ota_resources)
    endif()
endif()

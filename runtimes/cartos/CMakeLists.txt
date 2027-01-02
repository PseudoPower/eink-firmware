# 无名电子书上的 CartOS。与现有固件同仓、同分区表，是另一个 IDF 工程，互不影响：
#   python tools/firmware/build_board.py 470-cartos
# 板级、电源与存储源码直接取自 main/，硬件驱动取自 components/eink_bsp。
# CARTOS_DIR（环境变量）可指向另一份 CartOS 源码，用于联调。
cmake_minimum_required(VERSION 3.22)

get_filename_component(FW_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(CARTOS_DIR "$ENV{CARTOS_DIR}")
if(CARTOS_DIR STREQUAL "")
    set(CARTOS_DIR "${FW_ROOT}/external/cartos")
endif()
set(CARTOS_CARTVM_DIR "${FW_ROOT}/external/cartvm" CACHE PATH "" FORCE)
set(CARTOS_IBREADER_DIR "${FW_ROOT}/external/ibreader")
set(CARTOS_STB_DIR "${FW_ROOT}/external/ibreader/third_party" CACHE PATH "" FORCE)
set(CARTOS_MINIZ_DIR "${FW_ROOT}/external/inkbook/third_party" CACHE PATH "" FORCE)
set(IBR_ESP_READER_ONLY ON CACHE BOOL "" FORCE)
foreach(_dir IN ITEMS "${CARTOS_DIR}/cmake" "${CARTOS_CARTVM_DIR}" "${CARTOS_IBREADER_DIR}" "${FW_ROOT}/external/inkbook"
        "${FW_ROOT}/external/libweread/libweread")
    if(NOT EXISTS "${_dir}/CMakeLists.txt" AND NOT EXISTS "${_dir}/CartosEsp.cmake")
        message(FATAL_ERROR "Missing ${_dir}; initialize with git submodule update --init")
    endif()
endforeach()
if(NOT BSP_BOARD OR NOT EXISTS "${FW_ROOT}/components/eink_bsp/boards/${BSP_BOARD}/board.cmake")
    message(FATAL_ERROR "Build with tools/firmware/build_board.py 470-cartos or 397-cartos")
endif()

set(EXTRA_COMPONENT_DIRS
    "${FW_ROOT}/components/eink_bsp"
    "${FW_ROOT}/external/inkbook"
    "${FW_ROOT}/external/ibreader"
    "${CARTOS_DIR}/ports/esp32"
    "${CARTOS_DIR}/ports/esp32_eink"
    "${CARTOS_DIR}/ports/esp32_usb_disk"
    "${FW_ROOT}/components/esp-wifi-connect"
    "${FW_ROOT}/external/libweread/libweread")
set(COMPONENTS main)
add_compile_options(-Wno-missing-field-initializers)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# 收集组件依赖时看不到 CMake 变量，只能看到构建属性。
idf_build_set_property(BSP_BOARD ${BSP_BOARD})
if(FW_BUILD_VERSION)
    set(PROJECT_VER "${FW_BUILD_VERSION}")
endif()
# 与根工程相同：板级默认值变化后同步到已有的 sdkconfig。
set(_board_defaults)
foreach(_defaults IN LISTS SDKCONFIG_DEFAULTS)
    list(APPEND _board_defaults "${_defaults}")
    if(EXISTS "${_defaults}.${IDF_TARGET}")
        list(APPEND _board_defaults "${_defaults}.${IDF_TARGET}")
    endif()
endforeach()
set(_board_sync "${FW_ROOT}/tools/firmware/sync_board_config.py")
set(_board_state "${CMAKE_BINARY_DIR}/board-config-state.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_board_defaults} "${_board_sync}")
execute_process(COMMAND "${PYTHON}" "${_board_sync}" sync
    --config "${SDKCONFIG}" --state "${_board_state}" ${_board_defaults}
    COMMAND_ERROR_IS_FATAL ANY)
project(CartOS-Reader)
execute_process(COMMAND "${PYTHON}" "${_board_sync}" record
    --config "${SDKCONFIG}" --state "${_board_state}" ${_board_defaults}
    COMMAND_ERROR_IS_FATAL ANY)

foreach(_component IN ITEMS inkbook ibreader)
    idf_component_get_property(_lib ${_component} COMPONENT_LIB)
    target_compile_options(${_lib} PRIVATE -Wno-error=maybe-uninitialized)
endforeach()

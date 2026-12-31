# eink_bsp: pure-hardware Board Support Package component.
# Supports ESP-IDF two-pass component expansion (CMAKE_BUILD_EARLY_EXPANSION).

if(CMAKE_BUILD_EARLY_EXPANSION)
    set(_bsp_requires "")
    if(DEFINED BSP_BOARD AND NOT "${BSP_BOARD}" STREQUAL "")
        set(_bsp_manifest "${CMAKE_CURRENT_LIST_DIR}/boards/${BSP_BOARD}/board.cmake")
        if(NOT EXISTS "${_bsp_manifest}")
            message(FATAL_ERROR "eink_bsp: unknown BSP_BOARD='${BSP_BOARD}' (missing ${_bsp_manifest})")
        endif()
        set(BSP_BOARD_TARGET "")
        set(BSP_BOARD_SRCS "")
        set(BSP_BOARD_REQUIRES "")
        set(BSP_BOARD_LDFRAGMENTS "")
        set(BSP_BOARD_SOC_HOOKS "")
        include("${_bsp_manifest}")
        if(NOT "${BSP_BOARD_TARGET}" STREQUAL "${IDF_TARGET}")
            message(FATAL_ERROR
                "eink_bsp: BSP_BOARD='${BSP_BOARD}' requires target '${BSP_BOARD_TARGET}', got '${IDF_TARGET}'")
        endif()
        list(APPEND _bsp_requires ${BSP_BOARD_REQUIRES})
    else()
        file(GLOB _bsp_manifests "${CMAKE_CURRENT_LIST_DIR}/boards/*/board.cmake")
        list(SORT _bsp_manifests)
        foreach(_manifest IN LISTS _bsp_manifests)
            set(BSP_BOARD_TARGET "")
            set(BSP_BOARD_SRCS "")
            set(BSP_BOARD_REQUIRES "")
            set(BSP_BOARD_LDFRAGMENTS "")
            set(BSP_BOARD_SOC_HOOKS "")
            include("${_manifest}")
            if("${BSP_BOARD_TARGET}" STREQUAL "${IDF_TARGET}")
                list(APPEND _bsp_requires ${BSP_BOARD_REQUIRES})
            endif()
        endforeach()
    endif()
    list(REMOVE_DUPLICATES _bsp_requires)
    idf_component_register(
        INCLUDE_DIRS "include" "."
        REQUIRES ${_bsp_requires}
    )
    return()
endif()

# Pass 2: resolve active board from -DBSP_BOARD or Kconfig CONFIG_BSP_BOARD_*.
set(_bsp_active_board "")
if(DEFINED BSP_BOARD AND NOT "${BSP_BOARD}" STREQUAL "")
    set(_bsp_active_board "${BSP_BOARD}")
else()
    file(GLOB _bsp_manifests CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/boards/*/board.cmake")
    list(SORT _bsp_manifests)
    set(_bsp_matched "")
    foreach(_manifest IN LISTS _bsp_manifests)
        get_filename_component(_board_dir "${_manifest}" DIRECTORY)
        get_filename_component(_board_name "${_board_dir}" NAME)
        string(TOUPPER "${_board_name}" _board_upper)
        if(CONFIG_BSP_BOARD_${_board_upper})
            list(APPEND _bsp_matched "${_board_name}")
        endif()
    endforeach()
    list(LENGTH _bsp_matched _bsp_matched_count)
    if(NOT _bsp_matched_count EQUAL 1)
        message(FATAL_ERROR
            "eink_bsp: expected exactly one active CONFIG_BSP_BOARD_* selection, found ${_bsp_matched_count} (${_bsp_matched})")
    endif()
    list(GET _bsp_matched 0 _bsp_active_board)
endif()

set(_bsp_manifest "${CMAKE_CURRENT_LIST_DIR}/boards/${_bsp_active_board}/board.cmake")
if(NOT EXISTS "${_bsp_manifest}")
    message(FATAL_ERROR "eink_bsp: missing board manifest ${_bsp_manifest}")
endif()

set(BSP_BOARD_TARGET "")
set(BSP_BOARD_SRCS "")
set(BSP_BOARD_REQUIRES "")
set(BSP_BOARD_LDFRAGMENTS "")
set(BSP_BOARD_SOC_HOOKS "")
include("${_bsp_manifest}")

if(NOT "${BSP_BOARD_TARGET}" STREQUAL "${IDF_TARGET}")
    message(FATAL_ERROR
        "eink_bsp: board '${_bsp_active_board}' requires IDF_TARGET='${BSP_BOARD_TARGET}', got '${IDF_TARGET}'")
endif()

set(_bsp_srcs ${BSP_BOARD_SRCS} "src/bsp_defaults.c")
list(REMOVE_DUPLICATES _bsp_srcs)

set(_bsp_register_args
    SRCS ${_bsp_srcs}
    INCLUDE_DIRS "include" "."
    REQUIRES ${BSP_BOARD_REQUIRES}
)
if(BSP_BOARD_LDFRAGMENTS)
    list(APPEND _bsp_register_args LDFRAGMENTS ${BSP_BOARD_LDFRAGMENTS})
endif()

idf_component_register(${_bsp_register_args})

# LGPL-3.0 Scheme B compliance boundary: keep eink_bsp and all EPDiy objects
# strictly non-LTO so libeink_bsp.a remains relinkable even when app LTO is on.
set_property(TARGET ${COMPONENT_LIB} PROPERTY INTERPROCEDURAL_OPTIMIZATION FALSE)
foreach(_src IN LISTS _bsp_srcs)
    if(_src MATCHES "^drivers/display/epdiy/.*\\.c$")
        set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/${_src}"
            TARGET_DIRECTORY ${COMPONENT_LIB}
            APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
    endif()
endforeach()

foreach(_soc_hook IN LISTS BSP_BOARD_SOC_HOOKS)
    include("${CMAKE_CURRENT_LIST_DIR}/${_soc_hook}")
endforeach()

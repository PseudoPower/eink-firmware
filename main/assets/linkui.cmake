# Reuse the normal split-PNG encoder. Only build outputs go into this directory.
set(_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_encoder "${PROJECT_DIR}/managed_components/espressif__esp_mmap_assets/py_tool")
set(_script "${PROJECT_DIR}/tools/firmware/linkui_assets.py")
file(GLOB _icons CONFIGURE_DEPENDS "${BOARD_ASSET_DIR}/*.a2i1" "${BOARD_ASSET_DIR}/*.png")
file(GLOB_RECURSE _strings CONFIGURE_DEPENDS "*.c" "*.h" "*.cc" "*.cpp" "*.hpp")
add_custom_command(
    OUTPUT "${_gen}/linkui_icons.bin" "${_gen}/linkui_icons.inc" "${_gen}/linkui_font.bin"
    COMMAND "${PYTHON}" -B "${_script}" "${PROJECT_DIR}" "${_encoder}" "${BOARD_ASSET_DIR}"
        "${BOARD_FONT_FILE}" "${_gen}"
    DEPENDS "${_script}" "${_encoder}/spiffs_assets_gen.py" "${BOARD_FONT_FILE}" ${_icons} ${_strings}
    VERBATIM)
add_custom_target(linkui_assets DEPENDS "${_gen}/linkui_icons.inc" "${_gen}/linkui_icons.bin" "${_gen}/linkui_font.bin")
add_dependencies(${COMPONENT_LIB} linkui_assets)
target_sources(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/assets/linkui_fs.cc")
target_include_directories(${COMPONENT_LIB} PRIVATE "${_gen}")
target_add_binary_data(${COMPONENT_LIB} "${_gen}/linkui_icons.bin" BINARY)
target_add_binary_data(${COMPONENT_LIB} "${_gen}/linkui_font.bin" BINARY)

# 微信读书只在 470 上，见 main/CMakeLists.txt。
idf_build_get_property(_bsp BSP_BOARD)
set(_modules mod_audio mod_disk mod_files mod_font mod_ibreader mod_power)
set(_apps disk inkbook_reader music settings)
set(_requires ibreader)
if(_bsp STREQUAL "metalio_eink4_plus")
    list(APPEND _modules mod_weread mod_wifi)
    list(APPEND _apps weread)
    list(APPEND _requires libweread)
endif()
if(CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_register(REQUIRES ${_requires})
    return()
endif()
include(${CARTOS_DIR}/cmake/CartosEsp.cmake)
# 桌面不编进原生应用表，它以 .cart 形式放在 Flash 中，由解释器执行。
cartos_esp_component(
    MODULES ${_modules}
    APPS ${_apps}
    SRCS ${CARTOS_DIR}/ports/sim/cart_sim_pcm.c ${CARTOS_DIR}/hosts/common/paper_keys.c)
target_include_directories(${COMPONENT_LIB} PUBLIC ${CARTOS_DIR}/ports/sim)

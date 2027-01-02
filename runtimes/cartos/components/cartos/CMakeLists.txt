if(CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_register(REQUIRES ibreader)
    return()
endif()
include(${CARTOS_DIR}/cmake/CartosEsp.cmake)
# 桌面不编进原生应用表，它以 .cart 形式放在 Flash 中，由解释器执行。
cartos_esp_component(
    MODULES mod_audio mod_disk mod_files mod_font mod_ibreader mod_power
    APPS disk inkbook_reader music settings
    SRCS ${CARTOS_DIR}/ports/sim/cart_sim_pcm.c)
target_include_directories(${COMPONENT_LIB} PUBLIC ${CARTOS_DIR}/ports/sim)

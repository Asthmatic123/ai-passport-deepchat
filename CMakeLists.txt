cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/components/bsp"
                          "${CMAKE_CURRENT_SOURCE_DIR}/components/esp_lv_eaf_player")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

if(TEST_STREAM_ONLY)
    add_compile_definitions(TEST_STREAM_ONLY=1)
    message(STATUS "构建 TEST_STREAM_ONLY 测试版(纯推流,无 LVGL)")
endif()

project(FoloToy-AI-Passport)

cmake_minimum_required(VERSION 3.21)
project(WAB130 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(WAB_BUILD_ASIO_DRIVER "Build WAB ASIO COM driver DLL" OFF)
set(ASIO_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/asio_sdk" CACHE PATH "Path to ASIO SDK root")

add_library(wab_core STATIC
    src/core/AudioMatrix.cpp
    src/driver/AsioBridgeDriver.cpp
)

target_include_directories(wab_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

add_executable(wab_harness
    src/main.cpp
)

target_link_libraries(wab_harness PRIVATE wab_core)

if(WAB_BUILD_ASIO_DRIVER)
    if(NOT EXISTS "${ASIO_SDK_DIR}/common/asio.h")
        message(FATAL_ERROR "ASIO SDK not found. Set ASIO_SDK_DIR to a valid SDK root.")
    endif()

    add_library(wab_asio130 SHARED
        src/asio/WabAsio130.cpp
        src/asio/WabAsio130.manifest
        src/asio/WabAsio130.def
        "${ASIO_SDK_DIR}/common/combase.cpp"
        "${ASIO_SDK_DIR}/common/debugmessage.cpp"
        "${ASIO_SDK_DIR}/common/dllentry.cpp"
        "${ASIO_SDK_DIR}/common/register.cpp"
        "${ASIO_SDK_DIR}/host/pc/asiolist.cpp"
    )

    target_include_directories(wab_asio130
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            "${ASIO_SDK_DIR}/common"
            "${ASIO_SDK_DIR}/host/pc"
    )

    target_compile_definitions(wab_asio130 PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(wab_asio130 PRIVATE /Zc:strictStrings-)
    target_link_libraries(wab_asio130 PRIVATE wab_core ole32 avrt winmm comctl32)
    set_target_properties(wab_asio130 PROPERTIES OUTPUT_NAME "WabAsio130")

    add_executable(wab130_panel WIN32 src/tools/Wab130PanelMain.cpp)
    target_link_libraries(wab130_panel PRIVATE user32)
    add_dependencies(wab130_panel wab_asio130)
    add_custom_command(
        TARGET wab130_panel
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:wab_asio130>
                $<TARGET_FILE_DIR:wab130_panel>)
endif()

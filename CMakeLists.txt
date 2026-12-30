cmake_minimum_required(VERSION 3.16)

# ---------------------------------------------------------------------------
# ESP-IDF component mode: compile pure C11 core libraries (libs/reader,
# plus cross-platform libs/pal headers and libs/ui core). Depends on inkbook.
# ---------------------------------------------------------------------------
if(ESP_PLATFORM)
    file(GLOB IBR_READER_SRCS "${CMAKE_CURRENT_SOURCE_DIR}/libs/reader/src/*.c")
    file(GLOB IBR_UI_SRCS     "${CMAKE_CURRENT_SOURCE_DIR}/libs/ui/src/*.c")
    idf_component_register(
        SRCS
            ${IBR_READER_SRCS}
            ${IBR_UI_SRCS}
        INCLUDE_DIRS
            "libs/reader/include"
            "libs/pal/include"
            "libs/ui/include"
        REQUIRES
            inkbook
    )
    set_property(TARGET ${COMPONENT_LIB} PROPERTY C_STANDARD 11)
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wshadow)
    return()
endif()

# ---------------------------------------------------------------------------
# Desktop / POSIX / Raspberry Pi standalone or subproject mode
# ---------------------------------------------------------------------------
project(ibreader VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(IBR_IS_TOP_LEVEL ON)
else()
    set(IBR_IS_TOP_LEVEL OFF)
endif()

option(IBR_BUILD_APPS  "Build ibreader desktop / CLI executables" ${IBR_IS_TOP_LEVEL})
option(IBR_BUILD_TESTS "Build ibreader unit and headless UI tests" ${IBR_IS_TOP_LEVEL})
option(IBR_SANITIZE    "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(IBR_STRICT_WARN_FLAGS
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -Wshadow
)

# Always propagate IBR_SANITIZE (both ON and OFF) to inkbook cache so toggling
# -DIBR_SANITIZE=ON -> -DIBR_SANITIZE=OFF in the same build dir restores the
# 512 B stack-frame guard (-Wframe-larger-than=512) on ikb, reader, and ibr_ui.
if(IBR_SANITIZE)
    set(IKB_SANITIZE ON CACHE BOOL "Propagate sanitizer flag to inkbook subproject" FORCE)
    if(IBR_IS_TOP_LEVEL)
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=address,undefined)
    endif()
else()
    set(IKB_SANITIZE OFF CACHE BOOL "Propagate sanitizer flag to inkbook subproject" FORCE)
endif()

# Resolve inkbook (libikb) dependency if not already provided by parent project
if(NOT TARGET inkbook::ikb)
    if(NOT DEFINED IBREADER_INKBOOK_DIR)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/external/inkbook/CMakeLists.txt")
            set(IBREADER_INKBOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/inkbook")
        elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../inkbook/CMakeLists.txt")
            set(IBREADER_INKBOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../inkbook")
        else()
            message(FATAL_ERROR "inkbook not found; initialize external/inkbook submodule or set IBREADER_INKBOOK_DIR")
        endif()
    endif()
    add_subdirectory("${IBREADER_INKBOOK_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/inkbook" EXCLUDE_FROM_ALL)
endif()

# Layer 1: Zero-dependency C11 horizontal typesetting & L8/I4/I1 software rasterizer
add_library(reader STATIC
    libs/reader/src/rd_utf8.c
    libs/reader/src/rd_linebreak.c
    libs/reader/src/rd_shape.c
    libs/reader/src/rd_layout.c
    libs/reader/src/rd_raster.c
    libs/reader/src/rd_source_ikb.c
    libs/reader/src/rd_session.c
)
add_library(ibreader::reader ALIAS reader)
target_include_directories(reader
    PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/libs/reader/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/libs/reader/src"
)
target_link_libraries(reader PUBLIC inkbook::ikb)
target_compile_options(reader PRIVATE ${IBR_STRICT_WARN_FLAGS} -Wconversion)
if(NOT IBR_SANITIZE AND NOT CMAKE_C_FLAGS MATCHES "fsanitize")
    target_compile_options(reader PRIVATE -Wframe-larger-than=512)
endif()

# Layer 2: Pure C11 Declarative 5-View E-Ink UI Shell & Built-in Local Provider
add_library(ibr_ui STATIC
    libs/ui/src/ibr_ui_draw.c
    libs/ui/src/ibr_ui_views.c
    libs/ui/src/ibr_shell.c
    libs/ui/src/ibr_local_provider.c
    libs/ui/src/ibr_plugin_esp.c
)
add_library(ibreader::ui ALIAS ibr_ui)
target_include_directories(ibr_ui
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/pal/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/ui/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/ui/src"
)
target_link_libraries(ibr_ui PUBLIC ibreader::reader)
target_compile_options(ibr_ui PRIVATE ${IBR_STRICT_WARN_FLAGS} -Wconversion)
if(NOT IBR_SANITIZE AND NOT CMAKE_C_FLAGS MATCHES "fsanitize")
    target_compile_options(ibr_ui PRIVATE -Wframe-larger-than=512)
endif()

# Cross-platform PAL & Declarative Provider/Plugin SDK umbrella
add_library(ibreader_sdk INTERFACE)
add_library(ibreader::sdk ALIAS ibreader_sdk)
target_include_directories(ibreader_sdk INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/pal/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/ui/include"
)
target_link_libraries(ibreader_sdk INTERFACE ibreader::reader ibreader::ui)

# POSIX / desktop font & image adapters (always built so subprojects like
# weread-app can link ibreader::pal_posix even when IBR_BUILD_APPS=OFF)
find_package(Threads REQUIRED)
find_library(IBR_MATH_LIB m)

add_library(reader_app_adapters STATIC
    apps/reader/font_builtin.c
    apps/reader/font_ttf.c
    apps/reader/image_stb.c
)
add_library(ibreader::app_adapters ALIAS reader_app_adapters)
target_include_directories(reader_app_adapters
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/apps/reader"
)
target_include_directories(reader_app_adapters SYSTEM
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)
target_link_libraries(reader_app_adapters PUBLIC ibreader::reader inkbook::ikb_port)
if(IBR_MATH_LIB)
    target_link_libraries(reader_app_adapters PUBLIC "${IBR_MATH_LIB}")
endif()
target_compile_options(reader_app_adapters PRIVATE ${IBR_STRICT_WARN_FLAGS})

# Layer 3: POSIX / Headless / Desktop PAL + dlopen dynamic plugin loader
add_library(ibr_pal_posix STATIC
    libs/pal/posix/ibr_pal_posix.c
    libs/pal/posix/ibr_plugin_posix.c
)
add_library(ibreader::pal_posix ALIAS ibr_pal_posix)
target_include_directories(ibr_pal_posix
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/libs/pal/include"
)
target_link_libraries(ibr_pal_posix
    PUBLIC
        ibreader::ui
        reader_app_adapters
        Threads::Threads
        ${CMAKE_DL_LIBS}
)
target_compile_options(ibr_pal_posix PRIVATE ${IBR_STRICT_WARN_FLAGS})

if(IBR_BUILD_APPS)
    add_executable(ibreader-render apps/reader/main_render.c)
    target_include_directories(ibreader-render SYSTEM
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    )
    target_link_libraries(ibreader-render PRIVATE reader_app_adapters)
    target_compile_definitions(ibreader-render PRIVATE _POSIX_C_SOURCE=200809L)
    target_compile_options(ibreader-render PRIVATE ${IBR_STRICT_WARN_FLAGS})

    find_package(SDL2 QUIET)
    if(NOT SDL2_FOUND)
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(SDL2 QUIET sdl2)
        endif()
    endif()

    if(SDL2_FOUND)
        add_executable(ibreader apps/reader/main_sdl.c)
        target_link_libraries(ibreader PRIVATE ibr_pal_posix)
        if(TARGET SDL2::SDL2main)
            target_link_libraries(ibreader PRIVATE SDL2::SDL2main)
        endif()
        if(TARGET SDL2::SDL2)
            target_link_libraries(ibreader PRIVATE SDL2::SDL2)
        else()
            target_include_directories(ibreader SYSTEM PRIVATE ${SDL2_INCLUDE_DIRS})
            foreach(_sdl_inc IN LISTS SDL2_INCLUDE_DIRS)
                if(EXISTS "${_sdl_inc}/SDL2/SDL.h")
                    target_include_directories(ibreader SYSTEM PRIVATE "${_sdl_inc}/SDL2")
                endif()
            endforeach()
            if(SDL2_LIBRARY_DIRS)
                target_link_directories(ibreader PRIVATE ${SDL2_LIBRARY_DIRS})
            endif()
            target_link_libraries(ibreader PRIVATE ${SDL2_LIBRARIES})
        endif()
        target_compile_definitions(ibreader PRIVATE _POSIX_C_SOURCE=200809L)
        target_compile_options(ibreader PRIVATE ${IBR_STRICT_WARN_FLAGS})
    else()
        message(STATUS "SDL2 not found; skipping ibreader window binary")
    endif()
endif()

if(IBR_BUILD_TESTS)
    enable_testing()

    add_executable(test_reader tests/test_reader.c)
    target_include_directories(test_reader SYSTEM
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    )
    target_link_libraries(test_reader PRIVATE reader_app_adapters)
    target_compile_definitions(test_reader PRIVATE
        _POSIX_C_SOURCE=200809L
        IKB_TESTDATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/testdata"
    )
    if(IBR_BUILD_APPS)
        target_compile_definitions(test_reader PRIVATE
            IKB_RENDER_BIN="$<TARGET_FILE:ibreader-render>"
        )
    endif()
    target_compile_options(test_reader PRIVATE ${IBR_STRICT_WARN_FLAGS})
    add_test(NAME test_reader COMMAND test_reader)

    add_executable(test_sdl_reader
        apps/reader/main_sdl.c
        tests/test_sdl_reader.c
    )
    target_include_directories(test_sdl_reader PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/sdl_stub"
    )
    target_link_libraries(test_sdl_reader PRIVATE ibr_pal_posix)
    target_compile_definitions(test_sdl_reader PRIVATE
        _POSIX_C_SOURCE=200809L
        IKB_SDL_TEST_ENTRY=1
        IKB_TESTDATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/testdata"
    )
    target_compile_options(test_sdl_reader PRIVATE ${IBR_STRICT_WARN_FLAGS})
    add_test(NAME test_sdl_reader COMMAND test_sdl_reader)

    add_library(ibr_mock_plugin MODULE
        tests/mock_plugin.c
    )
    target_link_libraries(ibr_mock_plugin PRIVATE ibreader::sdk Threads::Threads)
    target_compile_options(ibr_mock_plugin PRIVATE ${IBR_STRICT_WARN_FLAGS})

    add_executable(test_pal_ui_shell
        tests/test_pal_ui_shell.c
    )
    target_link_libraries(test_pal_ui_shell PRIVATE ibr_pal_posix)
    add_dependencies(test_pal_ui_shell ibr_mock_plugin)
    target_compile_definitions(test_pal_ui_shell PRIVATE
        _POSIX_C_SOURCE=200809L
        IKB_TESTDATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/testdata"
        IBR_MOCK_PLUGIN_PATH="$<TARGET_FILE:ibr_mock_plugin>"
    )
    target_compile_options(test_pal_ui_shell PRIVATE ${IBR_STRICT_WARN_FLAGS})
    add_test(NAME test_pal_ui_shell COMMAND test_pal_ui_shell)
endif()

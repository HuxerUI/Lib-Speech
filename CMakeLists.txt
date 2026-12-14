cmake_minimum_required(VERSION 3.20)

# CMake initializes Apple deployment defaults during the first project() call.
# Explicit settings and toolchains retain ownership of their target platform.
if (CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        AND NOT CMAKE_TOOLCHAIN_FILE AND "$ENV{CMAKE_TOOLCHAIN_FILE}" STREQUAL ""
        AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target")
endif ()

project(lib_speech VERSION 0.1.0 LANGUAGES NONE)

include("${CMAKE_CURRENT_SOURCE_DIR}/HuxerUIProject.cmake")
if (HUXERUI_PROJECT_PLAN_ONLY)
    return()
endif ()

set(LIBRARY_SOURCE_FILES
        src/speech.cpp
)
if (ANDROID)
    list(APPEND LIBRARY_SOURCE_FILES platform/android/src/main/cpp/android_speech.cpp)
elseif (IOS)
    if (NOT HUXERUI_LIBRARY_GRAPH_ONLY)
        enable_language(OBJCXX)
    endif ()
    list(APPEND LIBRARY_SOURCE_FILES platform/ios/src/ios_speech.mm)
elseif (APPLE)
    list(APPEND LIBRARY_SOURCE_FILES platform/macos/src/macos_speech.mm)
elseif (WIN32)
    list(APPEND LIBRARY_SOURCE_FILES platform/windows/src/windows_speech.cpp)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND LIBRARY_SOURCE_FILES platform/linux/src/linux_speech.cpp)
elseif (EMSCRIPTEN)
    list(APPEND LIBRARY_SOURCE_FILES platform/web/src/web_speech.cpp)
else ()
    list(APPEND LIBRARY_SOURCE_FILES src/speech_unavailable.cpp)
endif ()

huxerui_add_library(huxerui_speech
        SOURCES
            ${LIBRARY_SOURCE_FILES}
        RESOURCES
            resources
        RESOURCE_NAMESPACE
            huxerui_speech
)

add_library(HuxerUI::Speech ALIAS huxerui_speech)

if (HUXERUI_LIBRARY_GRAPH_ONLY)
    return()
endif ()

target_include_directories(huxerui_speech PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:include>"
        PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

if (APPLE)
    target_compile_options(huxerui_speech PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(huxerui_speech PRIVATE
            "-framework Foundation"
            "-framework AVFoundation"
            "-framework Speech"
    )
elseif (WIN32)
    target_compile_definitions(huxerui_speech PRIVATE NOMINMAX)
    target_link_libraries(huxerui_speech PRIVATE windowsapp ole32)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    target_link_libraries(huxerui_speech PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
elseif (EMSCRIPTEN)
    set(speech_web_script "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/speech.js")
    set_property(TARGET huxerui_speech APPEND PROPERTY INTERFACE_LINK_DEPENDS "${speech_web_script}")
    target_link_options(huxerui_speech INTERFACE "SHELL:--pre-js \"${speech_web_script}\"" "--bind")
elseif (ANDROID)
    target_link_libraries(huxerui_speech PRIVATE log)
endif ()

option(HUXERUI_SPEECH_BUILD_TESTS "Build Lib-Speech contract tests" OFF)
if (HUXERUI_SPEECH_BUILD_TESTS)
    if (NOT TARGET HuxerUI::testing)
        find_package(HuxerUI CONFIG REQUIRED COMPONENTS testing)
    endif ()
    enable_testing()
    add_executable(speech_tests tests/speech_tests.cpp)
    target_compile_features(speech_tests PRIVATE cxx_std_20)
    target_include_directories(speech_tests PRIVATE src)
    target_link_libraries(speech_tests PRIVATE HuxerUI::Speech HuxerUI::testing)
    huxerui_enable_codegen(speech_tests)
    add_test(NAME speech_tests COMMAND speech_tests)
    set_tests_properties(speech_tests PROPERTIES TIMEOUT 30)
endif ()

cmake_minimum_required(VERSION 3.16)
project(amg_menu LANGUAGES CXX)
if(APPLE)
    enable_language(OBJCXX)   # FileDialog_mac.mm (NSOpenPanel)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)

# ---- GLFW (window + input) ----
FetchContent_Declare(
    glfw
    GIT_REPOSITORY https://github.com/glfw/glfw.git
    GIT_TAG        7b6aead9fb88b3623e3b3725ebb42670cbe4c579   # 3.4: a commit, as a tag can move
)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(glfw)

# ---- Dear ImGui (immediate-mode UI) ----
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        f401021d5a5d56fe2304056c391e78f81c8d4b8f   # v1.91.5
)
FetchContent_MakeAvailable(imgui)

add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
)
target_include_directories(imgui PUBLIC
    ${imgui_SOURCE_DIR}
    ${imgui_SOURCE_DIR}/backends
)
target_link_libraries(imgui PUBLIC glfw)

find_package(OpenGL REQUIRED)

# ---- embedded UI font: turned into a C array so no install path is needed ----
set(UI_FONT ${CMAKE_SOURCE_DIR}/assets/fonts/Michroma-Regular.ttf)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${UI_FONT})
file(READ ${UI_FONT} UI_FONT_HEX HEX)
string(REGEX REPLACE "(..)" "0x\\1," UI_FONT_BYTES "${UI_FONT_HEX}")
file(WRITE ${CMAKE_BINARY_DIR}/generated/MichromaFont.h
    "#pragma once\ninline const unsigned char kMichromaTtf[] = {${UI_FONT_BYTES}};\n")

# ---- application ----
add_executable(amg-menu MACOSX_BUNDLE
    src/main.cpp
    src/app/App.cpp
    src/util/Log.cpp
    src/util/ExePath.cpp
    src/util/SafeFile.cpp
    src/transport/SerialPort.cpp
    src/transport/Elm327.cpp
    src/transport/OpenPortParser.cpp
    src/transport/OpenPort.cpp
    src/transport/AdapterDetect.cpp
    src/uds/UdsClient.cpp
    src/cbf/CbfFile.cpp
    src/flow/Ic204Backup.cpp
    src/flow/CodingAnalyzer.cpp
    src/uds/Ic204KeyAlgo.cpp
    src/uds/Ic204SaltTable.cpp
    src/uds/UnlockEcuProvider.cpp
    src/flow/Ic204Coding.cpp
    src/flow/Ic204Lamp.cpp
    cmake/amg-menu.icns
)
# Copy the app icon into the bundle's Resources folder (Info.plist points at it
# via CFBundleIconFile). Harmless on non-Apple builds: the file is just ignored.
set_source_files_properties(cmake/amg-menu.icns PROPERTIES
    MACOSX_PACKAGE_LOCATION "Resources")
set_target_properties(amg-menu PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/cmake/Info.plist.in)
target_include_directories(amg-menu PRIVATE src ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(amg-menu PRIVATE imgui OpenGL::GL)
target_compile_definitions(amg-menu PRIVATE GL_SILENCE_DEPRECATION)

# native open-file dialog (NSOpenPanel on macOS, zenity/kdialog elsewhere)
if(APPLE)
    target_sources(amg-menu PRIVATE src/ui/FileDialog_mac.mm)
else()
    target_sources(amg-menu PRIVATE src/ui/FileDialog.cpp)
endif()

if(APPLE)
    target_link_libraries(amg-menu PRIVATE
        "-framework Cocoa" "-framework IOKit" "-framework CoreVideo"
        "-framework CoreFoundation")
endif()

# ---- safety tests: a simulated cluster and adapters, no car or GUI needed ----
enable_testing()
add_executable(safety-tests
    tests/safety_tests.cpp
    src/util/Log.cpp
    src/util/SafeFile.cpp
    src/util/ExePath.cpp
    src/transport/SerialPort.cpp
    src/transport/Elm327.cpp
    src/transport/OpenPortParser.cpp
    src/transport/OpenPort.cpp
    src/uds/UdsClient.cpp
    src/uds/Ic204KeyAlgo.cpp
    src/uds/Ic204SaltTable.cpp
    src/uds/UnlockEcuProvider.cpp
    src/flow/Ic204Backup.cpp
    src/flow/Ic204Coding.cpp
    src/flow/Ic204Lamp.cpp
)
target_include_directories(safety-tests PRIVATE src)
if(APPLE)
    target_link_libraries(safety-tests PRIVATE "-framework IOKit" "-framework CoreFoundation")
endif()
add_test(NAME safety-tests COMMAND safety-tests)

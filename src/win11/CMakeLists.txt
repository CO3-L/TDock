cmake_minimum_required(VERSION 3.20)
project(TDockWin11 VERSION 1.1 LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "TDock Win11 requires the x64 Visual Studio C++ toolchain and Windows 11 SDK.")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(TDockWin11Tap SHARED
    Win11Tap.cpp
    Win11TapExports.def
)
target_compile_features(TDockWin11Tap PRIVATE cxx_std_20)
target_compile_definitions(TDockWin11Tap PRIVATE
    UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00 NOMINMAX
)
target_compile_options(TDockWin11Tap PRIVATE /utf-8 /EHsc /bigobj /permissive-)
target_link_libraries(TDockWin11Tap PRIVATE
    runtimeobject ole32 oleaut32 user32 gdi32 shell32 propsys windowscodecs shcore shlwapi uuid d3d11 d2d1 dxgi
)

install(TARGETS TDockWin11Tap RUNTIME DESTINATION .)

add_executable(TDockWin11Test EXCLUDE_FROM_ALL
    ../../tests/win11/Win11StabilityTest.cpp
    ../../tests/win11/Win11XamlTest.cpp
    ../../tests/win11/Win11XamlTest.manifest
)
target_compile_features(TDockWin11Test PRIVATE cxx_std_20)
target_include_directories(TDockWin11Test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(TDockWin11Test PRIVATE
    UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00 NOMINMAX
)
target_compile_options(TDockWin11Test PRIVATE /utf-8 /EHsc /bigobj)
target_link_libraries(TDockWin11Test PRIVATE
    user32 gdi32 ole32 shell32 propsys windowscodecs shcore shlwapi runtimeobject uuid d3d11 d2d1 dxgi
)

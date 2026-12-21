cmake_minimum_required(VERSION 3.24)
project(GDIBHelper VERSION 1.0.2 LANGUAGES C CXX RC)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "请使用 Visual C++ 的 Win32 工具链构建盒子助手（-A Win32）。")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
FetchContent_Declare(miniz
    URL https://github.com/richgel999/miniz/releases/download/3.1.2/miniz-3.1.2.zip
    URL_HASH SHA256=f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a)
FetchContent_Declare(json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    SOURCE_SUBDIR unused)
FetchContent_Declare(webview2
    URL https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/1.0.3179.45/microsoft.web.webview2.1.0.3179.45.nupkg
    DOWNLOAD_NAME webview2.zip
    URL_HASH SHA256=70bd381c5d67f97a6a80294001cde125ab5b24b6d36098ad901d8e15efd752d0
    SOURCE_SUBDIR unused)
FetchContent_MakeAvailable(miniz json webview2)

add_library(miniz STATIC "${miniz_SOURCE_DIR}/miniz.c")
target_include_directories(miniz SYSTEM PUBLIC "${miniz_SOURCE_DIR}")
target_compile_definitions(miniz PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_library(helper STATIC src/files.cpp src/game.cpp src/iagd.cpp src/install.cpp src/migration.cpp
    src/package.cpp src/rules.cpp src/grimtools.cpp src/bd_rules.cpp)
target_include_directories(helper PUBLIC src)
target_include_directories(helper SYSTEM PRIVATE "${json_SOURCE_DIR}/include")
target_compile_definitions(helper PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(helper PUBLIC $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /permissive->)
target_link_libraries(helper PRIVATE miniz advapi32 bcrypt ole32 shell32 uuid winsqlite3 wininet)

add_executable(GDIBHelper WIN32 src/main.cpp src/bd_dialog.cpp src/bd_browser.cpp src/steam_guide.cpp src/app.rc)
target_include_directories(GDIBHelper SYSTEM PRIVATE "${webview2_SOURCE_DIR}/build/native/include")
target_link_libraries(GDIBHelper PRIVATE helper comctl32 gdiplus ole32 shell32 shlwapi uuid version
    "${webview2_SOURCE_DIR}/build/native/x86/WebView2LoaderStatic.lib")
target_link_options(GDIBHelper PRIVATE /MANIFEST:NO)

include(CTest)
if(BUILD_TESTING)
    add_executable(helper_tests tests/helper_tests.cpp)
    target_include_directories(helper_tests SYSTEM PRIVATE "${json_SOURCE_DIR}/include")
    target_link_libraries(helper_tests PRIVATE helper miniz ole32 winsqlite3)
    set(GDIB_SOURCE_DIR "" CACHE PATH "可选的配套 GDIB 源码根目录，用于过滤规则互操作测试")
    if(GDIB_SOURCE_DIR)
        target_sources(helper_tests PRIVATE "${GDIB_SOURCE_DIR}/src/core/filter_model.cpp")
        target_include_directories(helper_tests PRIVATE "${GDIB_SOURCE_DIR}/src")
        target_compile_definitions(helper_tests PRIVATE GDIB_INTEROP_TEST)
    endif()
    add_test(NAME helper_tests COMMAND helper_tests)
endif()

install(PROGRAMS "$<TARGET_FILE:GDIBHelper>" DESTINATION . RENAME "盒子助手.exe")
install(FILES README.md LICENSE DESTINATION .)
install(FILES "${miniz_SOURCE_DIR}/LICENSE" DESTINATION licenses RENAME miniz.txt)
install(FILES "${json_SOURCE_DIR}/LICENSE.MIT" DESTINATION licenses RENAME nlohmann-json.txt)
install(FILES "${webview2_SOURCE_DIR}/LICENSE.txt" DESTINATION licenses RENAME webview2.txt)
install(FILES "${webview2_SOURCE_DIR}/NOTICE.txt" DESTINATION licenses RENAME webview2-notice.txt)

# 显式使用 UTF-8 写入中文文件名，避免默认 ZIP 生成器使用构建机的本地代码页。
set(CPACK_GENERATOR External)
set(CPACK_EXTERNAL_ENABLE_STAGING ON)
set(CPACK_EXTERNAL_PACKAGE_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/tools/package.cmake")
set(CPACK_PACKAGE_FILE_NAME "盒子助手-v${PROJECT_VERSION}-windows-x64")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
include(CPack)

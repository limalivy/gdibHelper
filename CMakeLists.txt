cmake_minimum_required(VERSION 3.24)
project(GDIBHelper VERSION 1.0.2 LANGUAGES C CXX RC)

if(NOT WIN32 OR NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "Build GDIB Helper with Visual C++ for Win32 (-A Win32).")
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
FetchContent_MakeAvailable(miniz json)

add_library(miniz STATIC "${miniz_SOURCE_DIR}/miniz.c")
target_include_directories(miniz SYSTEM PUBLIC "${miniz_SOURCE_DIR}")
target_compile_definitions(miniz PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_library(helper STATIC src/files.cpp src/game.cpp src/install.cpp src/package.cpp)
target_include_directories(helper PUBLIC src)
target_include_directories(helper SYSTEM PRIVATE "${json_SOURCE_DIR}/include")
target_compile_definitions(helper PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(helper PUBLIC $<$<COMPILE_LANGUAGE:CXX>:/W4 /utf-8 /permissive->)
target_link_libraries(helper PRIVATE miniz advapi32 ole32 shell32 uuid)

add_executable(GDIBHelper WIN32 src/main.cpp src/steam_guide.cpp src/app.rc)
target_link_libraries(GDIBHelper PRIVATE helper comctl32 gdiplus ole32 shell32 shlwapi uuid)
target_link_options(GDIBHelper PRIVATE /MANIFEST:NO)

include(CTest)
if(BUILD_TESTING)
    add_executable(helper_tests tests/helper_tests.cpp)
    target_link_libraries(helper_tests PRIVATE helper miniz ole32)
    add_test(NAME helper_tests COMMAND helper_tests)
endif()

install(TARGETS GDIBHelper RUNTIME DESTINATION .)
install(FILES README.md LICENSE DESTINATION .)
install(FILES "${miniz_SOURCE_DIR}/LICENSE" DESTINATION licenses RENAME miniz.txt)
install(FILES "${json_SOURCE_DIR}/LICENSE.MIT" DESTINATION licenses RENAME nlohmann-json.txt)

set(CPACK_GENERATOR ZIP)
set(CPACK_PACKAGE_FILE_NAME "GDIBHelper-v${PROJECT_VERSION}-windows-x64")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY OFF)
include(CPack)

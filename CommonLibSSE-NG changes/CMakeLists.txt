# Builds CommonLibSSE-NG (CharmedBaryon, commit b93280e8, MIT) as the static library RecoilingBuns.dll links - see
# CHANGES.txt. Not the library's own CMakeLists: no vcpkg, the sources from its cmake/sourcelist.cmake.
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCLIB_SOURCE=<tree> -DCLIB_DEPS=<folder>
#   cmake --build build
#   CLIB_SOURCE  the CommonLibSSE-NG tree at commit b93280e8 with this folder's include\ and src\ copied over it
#   CLIB_DEPS    a folder with include\fmt ({fmt} 12.1.0), include\spdlog (spdlog 1.16.0) and include\rapidcsv.h (8.90)
# Output: build\CommonLibSSE.lib (MSVC 14.51 x64, static runtime /MT, like the plugin).
cmake_minimum_required(VERSION 3.21)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
project(CommonLibSSE_MIT LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CLIB_SOURCE "" CACHE PATH "the CommonLibSSE-NG tree with the changed files")
set(CLIB_DEPS "" CACHE PATH "the folder with include\\fmt, include\\spdlog and include\\rapidcsv.h")
if(NOT CLIB_SOURCE OR NOT CLIB_DEPS)
    message(FATAL_ERROR "set CLIB_SOURCE and CLIB_DEPS (see the top of CMakeLists.txt)")
endif()

include("${CLIB_SOURCE}/cmake/sourcelist.cmake")
list(FILTER SOURCES INCLUDE REGEX "\\.cpp$")
list(TRANSFORM SOURCES PREPEND "${CLIB_SOURCE}/")

add_library(CommonLibSSE STATIC ${SOURCES})
target_compile_definitions(CommonLibSSE PUBLIC
    WINVER=0x0601 _WIN32_WINNT=0x0601
    ENABLE_SKYRIM_SE=1 ENABLE_SKYRIM_AE=1 ENABLE_SKYRIM_VR=1 HAS_SKYRIM_MULTI_TARGETING=1
    SPDLOG_COMPILED_LIB SPDLOG_FMT_EXTERNAL)
target_include_directories(CommonLibSSE PUBLIC "${CLIB_SOURCE}/include" PRIVATE "${CLIB_DEPS}/include")
target_compile_options(CommonLibSSE PRIVATE /utf-8 /EHsc /we4715
    /wd4005 /wd4061 /wd4068 /wd4200 /wd4201 /wd4265 /wd4266 /wd4371 /wd4514 /wd4582 /wd4583
    /wd4623 /wd4625 /wd4626 /wd4710 /wd4711 /wd4820 /wd4996 /wd5026 /wd5027 /wd5045 /wd5053
    /wd5204 /wd5220)
target_precompile_headers(CommonLibSSE PRIVATE "${CLIB_SOURCE}/include/SKSE/Impl/PCH.h")

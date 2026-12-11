cmake_minimum_required(VERSION 3.20)
project(WinlatorLink VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "WinlatorLink (lado PC) suporta apenas Windows.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---------------------------------------------------------------- SDL2
find_package(SDL2 CONFIG REQUIRED)
if(TARGET SDL2::SDL2)
  set(WL_SDL2_TARGET SDL2::SDL2)
else()
  set(WL_SDL2_TARGET SDL2::SDL2-static)
endif()

# -------------------------------------------------------------- FFmpeg
# Use -DFFMPEG_ROOT=<pasta> ou a variavel de ambiente FFMPEG_ROOT (ou vcpkg).
set(FFMPEG_ROOT "" CACHE PATH "Pasta raiz do FFmpeg (include/ e lib/)")

find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h
  HINTS ${FFMPEG_ROOT} $ENV{FFMPEG_ROOT}
  PATH_SUFFIXES include
  REQUIRED)

set(WL_FFMPEG_LIBS "")
foreach(_lib avcodec avutil swresample)
  find_library(FFMPEG_${_lib}_LIBRARY
    NAMES ${_lib}
    HINTS ${FFMPEG_ROOT} $ENV{FFMPEG_ROOT}
    PATH_SUFFIXES lib
    REQUIRED)
  list(APPEND WL_FFMPEG_LIBS ${FFMPEG_${_lib}_LIBRARY})
endforeach()

# -------------------------------------------------------------- Alvo
add_executable(winlatorlink
  common/protocol.h
  src/main.cpp
  src/file_server.hpp
  src/file_server.cpp
  src/stream_client.hpp
  src/stream_client.cpp
  src/pe_analyzer.hpp
  src/pe_analyzer.cpp
  src/adb_bridge.hpp
  src/adb_bridge.cpp)

target_include_directories(winlatorlink PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${FFMPEG_INCLUDE_DIR})

target_compile_definitions(winlatorlink PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  _WIN32_WINNT=0x0A00
  _CRT_SECURE_NO_WARNINGS)

if(MSVC)
  target_compile_options(winlatorlink PRIVATE /W4 /utf-8 /permissive-)
else()
  target_compile_options(winlatorlink PRIVATE -Wall -Wextra)
endif()

if(TARGET SDL2::SDL2main)
  target_link_libraries(winlatorlink PRIVATE SDL2::SDL2main)
endif()

target_link_libraries(winlatorlink PRIVATE
  ${WL_SDL2_TARGET}
  ${WL_FFMPEG_LIBS}
  ws2_32
  xinput
  comdlg32
  bcrypt
  ole32
  user32)

cmake_minimum_required(VERSION 3.22.1)
project(winlatorlink LANGUAGES CXX)

if(ANDROID_PLATFORM_LEVEL LESS 26)
  message(FATAL_ERROR "WinlatorLink requer ANDROID_PLATFORM >= android-26")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Diretorio que contem common/protocol.h
set(WL_ROOT "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH "Raiz que contem common/protocol.h")

add_library(winlatorfs_hook SHARED libwinlatorfs_hook.cpp)
target_include_directories(winlatorfs_hook PRIVATE ${WL_ROOT})
target_compile_options(winlatorfs_hook PRIVATE
  -O2 -fvisibility=hidden -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -Wall -Wextra)
target_link_options(winlatorfs_hook PRIVATE
  -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=16384)
target_link_libraries(winlatorfs_hook PRIVATE dl log)

add_library(media_encoder_jni SHARED media_encoder_jni.cpp)
target_include_directories(media_encoder_jni PRIVATE ${WL_ROOT})
target_compile_options(media_encoder_jni PRIVATE -O2 -fvisibility=hidden -Wall -Wextra)
target_link_options(media_encoder_jni PRIVATE -Wl,-z,max-page-size=16384)
target_link_libraries(media_encoder_jni PRIVATE mediandk android EGL GLESv2 log)
add_subdirectory(winlatorlink)
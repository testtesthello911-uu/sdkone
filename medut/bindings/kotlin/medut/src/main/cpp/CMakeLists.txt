# JNI layer for the Kotlin binding, linked against the prebuilt core.
#
# libsdkone.so comes prebuilt per ABI (scripts/build-android.sh); only this
# small shim is compiled here, so building the AAR needs no OpenSSL or
# libre toolchain.
cmake_minimum_required(VERSION 3.22.1)
project(sdkone_jni C)

set(MEDUT_JNILIBS "" CACHE PATH "Directory holding <abi>/libsdkone.so")
set(MEDUT_INCLUDE "" CACHE PATH "Directory holding medut.h")

add_library(medut SHARED IMPORTED)
set_target_properties(medut PROPERTIES
  IMPORTED_LOCATION "${MEDUT_JNILIBS}/${ANDROID_ABI}/libsdkone.so"
  # The core is linked without an SONAME. Without this, CMake links it by
  # full path and that build-machine path ends up as libsdkone_jni.so's
  # DT_NEEDED entry; with it the link is -lmedut and the entry is libsdkone.so.
  IMPORTED_NO_SONAME TRUE)

add_library(sdkone_jni SHARED sdkone_jni.c)
target_include_directories(sdkone_jni PRIVATE "${MEDUT_INCLUDE}")
target_compile_options(sdkone_jni PRIVATE -Wall -Wextra -Werror)
# 16 KB pages (Android 15+ devices); the core is aligned the same way.
target_link_options(sdkone_jni PRIVATE "-Wl,-z,max-page-size=16384")
target_link_libraries(sdkone_jni PRIVATE medut)

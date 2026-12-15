# SilkSong-Neon M1 probe: the only library CMake builds is libentry.so.
# Worker 2/3 stage prebuilt .so files in entry/libs/arm64-v8a/ instead; those are
# packed verbatim into the HAP (nativeLib.collectAllLibs=true) and dlopen()ed by
# this module at runtime.
cmake_minimum_required(VERSION 3.5.0)
project(silksong_m1_entry)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Never bake the build machine's absolute paths into libentry.so.
set(CMAKE_SKIP_RPATH TRUE)
set(CMAKE_SKIP_BUILD_RPATH TRUE)
set(CMAKE_BUILD_WITH_INSTALL_RPATH FALSE)
set(CMAKE_INSTALL_RPATH "")

if(NOT DEFINED OHOS_ARCH)
  set(OHOS_ARCH arm64-v8a)
endif()

add_library(entry SHARED entry_probe.cpp)

# fake_jni.h (Worker 3's Java-free runtime) lives in the repo's native/host/.
# We only use its types here and dlsym() the functions from the staged
# libfake_jni.so, so this is a header-only include, not a link dependency.
target_include_directories(entry PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../native/host)

# Static libc++ on purpose: with the shared STL the toolchain injects
# libc++_shared.so into libs/arm64-v8a, which would become a second C++ runtime
# in the process (docs/DEVICE_AND_SIGNING.md §3.4).
target_link_libraries(entry PUBLIC
  -static-libstdc++
  libace_napi.z.so
  libace_ndk.z.so
  libnative_window.so
  libhilog_ndk.z.so)

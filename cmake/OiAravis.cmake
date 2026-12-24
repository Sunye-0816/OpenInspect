# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# Aravis（直连 GigE Vision、USB3 Vision 相机的库）。只在 OI_WITH_ARAVIS=ON 时由根 CMakeLists.txt 包含。
#
# Aravis、GLib 和 USB3 相机用的 libusb 来自 vcpkg.json 的 camera 特性。它们是 LGPL，按 AGENTS.md 第 1 节第 3 条只能动态链接：
# Windows 的 x64-windows 本来就是动态库，macOS、Linux 用 cmake/vcpkg-triplets 里的三元组把它们改成动态库。
# vcpkg 只给它们装了 pkg-config 文件，所以用 pkg-config 查找。pkg-config 程序优先用 camera 特性里的 pkgconf
# （vcpkg 的宿主工具），这样没有 Homebrew 的 Mac 和 Windows 也不用另装。
#
# 不用 vcpkg 时（例如 Linux 上用系统的 libaravis-dev 试编译），按 CMAKE_PREFIX_PATH 和系统路径找。
#
# 提供：
#   oi::aravis   接口目标，链接它就能 #include <arv.h> 并链接 Aravis、GLib（gobject、gio）。
#                Aravis 带 USB3 Vision 时（arvfeatures.h 的 ARAVIS_HAS_USB 为 1）还能 #include <libusb.h>、链接 libusb。
#                Windows、Linux 上带，macOS 上不带（原因见 vcpkg.json）。

if(NOT PKG_CONFIG_EXECUTABLE AND DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_HOST_TRIPLET)
  find_program(PKG_CONFIG_EXECUTABLE
    NAMES pkgconf pkg-config
    PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_HOST_TRIPLET}/tools/pkgconf"
    NO_DEFAULT_PATH)
endif()
find_package(PkgConfig REQUIRED)

# 用 vcpkg 时只在 vcpkg 装好的 Release 版 .pc 文件里找（PKG_CONFIG_LIBDIR 换掉默认的系统目录），
# 不会混进系统里的同名库。Visual Studio 这类多配置生成器没有 CMAKE_BUILD_TYPE，vcpkg 会把 debug 目录
# 排在前面，Release 配置就会链接到 Debug 版，所以一律用 Release 版。Aravis、GLib 只有 C 接口，内存都由
# 它们自己分配和释放，Debug 版的插件链接 Release 版的库没有问题。
if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
  set(ENV{PKG_CONFIG_LIBDIR} "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib/pkgconfig")
  set(ENV{PKG_CONFIG_PATH} "")
  set(PKG_CONFIG_USE_CMAKE_PREFIX_PATH OFF)
else()
  set(PKG_CONFIG_USE_CMAKE_PREFIX_PATH ON)
endif()
pkg_check_modules(OI_ARAVIS REQUIRED IMPORTED_TARGET aravis-0.8)
message(STATUS "Aravis ${OI_ARAVIS_VERSION}: ${OI_ARAVIS_LINK_LIBRARIES}")

set(OI_ARAVIS_USB OFF)
foreach(dir IN LISTS OI_ARAVIS_INCLUDE_DIRS)
  if(EXISTS "${dir}/arvfeatures.h")
    file(STRINGS "${dir}/arvfeatures.h" has_usb REGEX "^#define[ \t]+ARAVIS_HAS_USB[ \t]+1")
    if(has_usb)
      set(OI_ARAVIS_USB ON)
    endif()
  endif()
endforeach()
if(OI_ARAVIS_USB)
  pkg_check_modules(OI_LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
  message(STATUS "libusb ${OI_LIBUSB_VERSION}: ${OI_LIBUSB_LINK_LIBRARIES}")
else()
  message(STATUS "Aravis has no USB3 Vision support here, only GigE Vision cameras will work")
endif()

# LGPL 的库必须是动态库。Windows 上从文件名分不出 .lib 是导入库还是静态库，这里只查 macOS、Linux 的 .a；
# tests/camera/test_aravis_runtime.cpp 运行时在三个平台上都再查一次。
if(NOT WIN32)
  foreach(lib IN LISTS OI_ARAVIS_LINK_LIBRARIES OI_LIBUSB_LINK_LIBRARIES)
    get_filename_component(lib_name "${lib}" NAME)
    if(lib_name MATCHES "(aravis|glib|gobject|gio|gmodule|gthread|intl|iconv|usb)" AND lib_name MATCHES "\\.a$")
      message(FATAL_ERROR
        "${lib} is a static library, but LGPL libraries must be linked dynamically "
        "(AGENTS.md section 1.3). Configure with the overlay triplets in cmake/vcpkg-triplets "
        "(the dev-camera preset does this).")
    endif()
  endforeach()
endif()

add_library(oi_aravis INTERFACE)
add_library(oi::aravis ALIAS oi_aravis)
target_link_libraries(oi_aravis INTERFACE PkgConfig::OI_ARAVIS)
if(OI_ARAVIS_USB)
  target_link_libraries(oi_aravis INTERFACE PkgConfig::OI_LIBUSB)
endif()

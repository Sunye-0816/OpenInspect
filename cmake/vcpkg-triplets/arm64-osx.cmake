# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 和 vcpkg 自带的 arm64-osx 相同（库默认静态链接），只是 LGPL 的库改成动态链接：
# AGENTS.md 第 1 节第 3 条要求 LGPL 只能动态链接。只有带相机的预设（dev-camera）用这个目录。
# 改动这里会让这个平台上的 vcpkg 包全部重新编译一次。
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

set(VCPKG_CMAKE_SYSTEM_NAME Darwin)
set(VCPKG_OSX_ARCHITECTURES arm64)

# Aravis 和它依赖的 GLib、libintl、libiconv 是 LGPL。
if(PORT MATCHES "^(aravis|glib|gettext-libintl|libiconv)$")
  set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()

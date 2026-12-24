# Copyright (c) Microsoft Corporation
# SPDX-License-Identifier: MIT
#
# 从 vcpkg.json 的 builtin-baseline 里的 ports/aravis 复制来（vcpkg 是 MIT 许可），改了两处：libusb 不带 udev
# （Linux 上不用再装 libudev，插拔用内核的 netlink 通知），多打两个补丁：
# - usb-return-checks.patch：Aravis 0.8.36 不检查 libusb 的返回值，Windows 上读不到描述符的 USB 设备（例如休眠的摄像头）会让
#   查找相机的程序崩溃，相机报的图像大小是 0 时会除以 0。照 Aravis 0.9.3 的修法。
# - usb-stream-races.patch：USB 取图的两个线程之间有竞争，电脑很忙时缓冲区会一个个丢掉，丢光以后再也没有图，要重新开始
#   采集才恢复；停止采集时可能用到已经释放的内存。上游的 0.9.3 和 main 分支还没修。
# 升级 vcpkg 的 builtin-baseline 时把这个目录和新的 ports/aravis 对一遍；上游带了这些修正以后删掉这个目录，
# 连同 CMakePresets.json 里的 VCPKG_OVERLAY_PORTS。
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO AravisProject/aravis
    REF "${VERSION}"
    SHA512 5c9b8ad5d2a4da9f0b31e99a4f817450f5c498507e8e4a5f2b3af2f3976eecbdabbea2112d6039aba3c077a3f4259c6ccc8e6f2d8d787938f139a221cacb4dec
    HEAD_REF main
    PATCHES
        usb-return-checks.patch
        usb-stream-races.patch
)

set(OPTIONS "")
set(OPTIONS_RELEASE "")
if("usb" IN_LIST FEATURES)
    list(APPEND OPTIONS -Dusb=enabled)
else()
    list(APPEND OPTIONS -Dusb=disabled)
endif()
if("packet-socket" IN_LIST FEATURES)
    list(APPEND OPTIONS -Dpacket-socket=enabled)
else()
    list(APPEND OPTIONS -Dpacket-socket=disabled)
endif()
if("fast-heartbeat" IN_LIST FEATURES)
    list(APPEND OPTIONS -Dfast-heartbeat=true)
else()
    list(APPEND OPTIONS -Dfast-heartbeat=false)
endif()
if("introspection" IN_LIST FEATURES)
    list(APPEND OPTIONS_RELEASE -Dintrospection=enabled)
    vcpkg_get_gobject_introspection_programs(PYTHON3 GIR_COMPILER GIR_SCANNER)
else()
    list(APPEND OPTIONS_RELEASE -Dintrospection=disabled)
endif()

vcpkg_configure_meson(
    SOURCE_PATH
        "${SOURCE_PATH}"
    OPTIONS
        ${OPTIONS}
        -Dviewer=disabled
        -Dgst-plugin=disabled
    OPTIONS_RELEASE
        ${OPTIONS_RELEASE}
    OPTIONS_DEBUG
        -Dintrospection=disabled
    ADDITIONAL_BINARIES
        "glib-mkenums='${CURRENT_HOST_INSTALLED_DIR}/tools/glib/glib-mkenums'"
        "glib-compile-resources='${CURRENT_HOST_INSTALLED_DIR}/tools/glib/glib-compile-resources${VCPKG_HOST_EXECUTABLE_SUFFIX}'"
        "g-ir-compiler='${GIR_COMPILER}'"
        "g-ir-scanner='${GIR_SCANNER}'"
)
vcpkg_install_meson(ADD_BIN_TO_PATH)

vcpkg_copy_pdbs()

vcpkg_fixup_pkgconfig()

vcpkg_copy_tools(
    AUTO_CLEAN
    TOOL_NAMES
        arv-camera-test-0.8
        arv-fake-gv-camera-0.8
        arv-test-0.8
        arv-tool-0.8
)

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")

# GigE Vision、USB3 Vision 相机驱动插件（acquire.aravis）：依赖 Aravis（LGPL 动态链接）与 OpenCV（仅用于 Bayer 去马赛克）。
oi_add_plugin(acquire_aravis
  COMPONENT camera
  SOURCES
    aravis_driver.cpp
    usb_cameras.cpp
  LIBS
    oi::camera_pixels
    oi::genicam_features
    oi::aravis)
if(NOT WIN32)
  # macOS、Linux 上装好的插件按绝对路径找 vcpkg 编成动态库的 Aravis、GLib（cmake/OiInstall.cmake）。
  set_property(TARGET oi_plugin_acquire_aravis APPEND PROPERTY INSTALL_RPATH ${OI_ARAVIS_LIBRARY_DIRS})
endif()

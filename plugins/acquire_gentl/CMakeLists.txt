# 通过相机厂商自带的 GenTL 驱动（.cti，用户自己装）取图的插件（acquire.gentl）。相机参数用 Aravis（LGPL 动态链接）
# 读写，OpenCV 只用于 Bayer 去马赛克。
oi_add_plugin(acquire_gentl
  COMPONENT camera
  SOURCES
    gentl_driver.cpp
    gentl_device.cpp
    gentl_stream.cpp
    producer.cpp
  LIBS
    oi::camera_pixels
    oi::genicam_features
    oi::aravis)
if(NOT WIN32)
  # macOS、Linux 上装好的插件按绝对路径找 vcpkg 编成动态库的 Aravis、GLib（cmake/OiInstall.cmake）。
  set_property(TARGET oi_plugin_acquire_gentl APPEND PROPERTY INSTALL_RPATH ${OI_ARAVIS_LIBRARY_DIRS})
endif()

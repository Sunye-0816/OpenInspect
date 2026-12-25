# 像素格式转换纯函数（不依赖 Aravis，供插件与单元测试共用）。
add_library(oi_acquire_aravis_pixel_convert STATIC pixel_convert.cpp)
target_include_directories(oi_acquire_aravis_pixel_convert PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_acquire_aravis_pixel_convert PUBLIC oi::core oi::cv_bridge opencv_imgproc)
set_target_properties(oi_acquire_aravis_pixel_convert PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

# GigE Vision、USB3 Vision 相机驱动插件（acquire.aravis）：依赖 Aravis（LGPL 动态链接）与 OpenCV（仅用于 Bayer 去马赛克）。
oi_add_plugin(acquire_aravis
  COMPONENT camera
  SOURCES
    aravis_driver.cpp
    usb_cameras.cpp
  LIBS
    oi_acquire_aravis_pixel_convert
    oi::aravis
    oi::cv_bridge
    opencv_imgproc)
if(NOT WIN32)
  # macOS、Linux 上装好的插件按绝对路径找 vcpkg 编成动态库的 Aravis、GLib（cmake/OiInstall.cmake）。
  set_property(TARGET oi_plugin_acquire_aravis APPEND PROPERTY INSTALL_RPATH ${OI_ARAVIS_LIBRARY_DIRS})
endif()

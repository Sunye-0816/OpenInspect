# 每个子目录是一个插件。新插件在这里添加。
add_subdirectory(example_threshold)
add_subdirectory(calib_to_world)
add_subdirectory(io_modbus_tcp)

# 依赖 OpenCV 的部分只在 OI_WITH_OPENCV=ON 时编译。
if(OI_WITH_OPENCV)
  add_subdirectory(common)
  add_subdirectory(locate_shape_match)
  add_subdirectory(measure_caliper)
endif()

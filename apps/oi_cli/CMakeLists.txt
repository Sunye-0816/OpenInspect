# PGM/PPM 读取单独编成静态库，测试（tests/cli）直接链接它。
add_library(oi_cli_netpbm STATIC netpbm.cpp)
target_include_directories(oi_cli_netpbm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_cli_netpbm PUBLIC oi::core)

add_executable(oi_cli main.cpp)
target_link_libraries(oi_cli PRIVATE oi_cli_netpbm oi::core)
if(WIN32)
  # 让命令行参数按 UTF-8 传进来（中文路径），见 oi_cli.manifest。
  target_sources(oi_cli PRIVATE oi_cli.manifest)
endif()
# 带 OpenCV 编译时用 oi::cv_imgio 读 PNG、JPEG、BMP 等，并提供 calibrate 子命令；否则只读 PGM/PPM。
if(TARGET oi::cv_imgio)
  # 标定（oi_cli calibrate）单独编成静态库，测试（tests/opencv/test_calibrate.cpp）直接链接它。
  add_library(oi_cli_calibrate STATIC calibrate.cpp)
  target_include_directories(oi_cli_calibrate PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(oi_cli_calibrate PUBLIC oi::core oi::cv_imgio opencv_calib3d opencv_imgproc)

  target_link_libraries(oi_cli PRIVATE oi::cv_imgio oi_cli_calibrate)
  target_compile_definitions(oi_cli PRIVATE OI_CLI_WITH_OPENCV=1)
endif()

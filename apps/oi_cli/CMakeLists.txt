# PGM/PPM 读取单独编成静态库，测试（tests/cli）直接链接它。
add_library(oi_cli_netpbm STATIC netpbm.cpp)
target_include_directories(oi_cli_netpbm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_cli_netpbm PUBLIC oi::core)

# bench 的统计与字段提取只用标准 C++，单独编成静态库供测试（tests/cli）直接链接。
add_library(oi_cli_bench_stats STATIC bench_stats.cpp)
target_include_directories(oi_cli_bench_stats PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_cli_bench_stats PUBLIC oi::core)

# grab 的帧文件名生成、丢帧统计与软件触发配置只用标准 C++，单独编成静态库供测试直接链接。
add_library(oi_cli_camera_utils STATIC camera_grab_utils.cpp)
target_include_directories(oi_cli_camera_utils PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_cli_camera_utils PUBLIC oi::core)

# live 的工位运行逻辑、重连、软件触发、总判定、统计、异步存图与异步打印只用标准 C++，单独编成静态库供测试直接链接。
find_package(Threads REQUIRED)
add_library(oi_cli_live STATIC live_runner.cpp camera_set.cpp live_saver.cpp live_printer.cpp)
target_include_directories(oi_cli_live PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_cli_live
  PUBLIC oi::core oi_cli_bench_stats oi_cli_camera_utils
  PRIVATE Threads::Threads)

add_executable(oi_cli main.cpp image_io.cpp bench.cpp camera_cli.cpp live_cli.cpp python_cli.cpp)
target_link_libraries(oi_cli PRIVATE oi_cli_netpbm oi_cli_live oi_python_host oi::core)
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

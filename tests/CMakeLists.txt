add_executable(oi_core_tests core/test_main.cpp)
target_link_libraries(oi_core_tests PRIVATE oi::core)
if(OI_BUILD_PLUGINS)
  add_dependencies(oi_core_tests oi_plugin_example_threshold)
  target_compile_definitions(oi_core_tests PRIVATE
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
    OI_TEST_PLUGIN_DIR="$<TARGET_FILE_DIR:oi_plugin_example_threshold>")
endif()
add_test(NAME oi_core_tests COMMAND oi_core_tests)

# PluginLoader 要能找到放在插件旁边的依赖库（Windows 默认只在程序目录、系统目录和 PATH 里找）。
# 测试插件 oi_plugin_test_dep 链接 oi_test_plugin_dep，两个都输出到 bin/plugin_dep_test/，不和测试程序放在一起，
# 也不在 bin/plugins/ 里（那里的插件会被目录扫描的测试和 oi_cli 加载）。
if(OI_BUILD_PLUGINS)
  set(oi_plugin_dep_dir ${CMAKE_BINARY_DIR}/bin/plugin_dep_test)
  add_library(oi_test_plugin_dep SHARED plugin_dep/dep_library.cpp)
  target_include_directories(oi_test_plugin_dep PRIVATE
    $<TARGET_PROPERTY:oi_core,INTERFACE_INCLUDE_DIRECTORIES>)
  add_library(oi_plugin_test_dep MODULE plugin_dep/dep_plugin.cpp)
  target_link_libraries(oi_plugin_test_dep PRIVATE oi::core oi_test_plugin_dep)
  set_target_properties(oi_plugin_test_dep PROPERTIES
    PREFIX ""
    SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}")
  foreach(target oi_test_plugin_dep oi_plugin_test_dep)
    set_target_properties(${target} PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY ${oi_plugin_dep_dir}
      RUNTIME_OUTPUT_DIRECTORY ${oi_plugin_dep_dir})
    foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
      string(TOUPPER ${cfg} CFG)
      set_target_properties(${target} PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY_${CFG} ${oi_plugin_dep_dir}
        RUNTIME_OUTPUT_DIRECTORY_${CFG} ${oi_plugin_dep_dir})
    endforeach()
  endforeach()
  add_dependencies(oi_core_tests oi_plugin_test_dep)
  target_compile_definitions(oi_core_tests PRIVATE
    OI_TEST_DEP_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_dep>"
    OI_TEST_DEP_LIBRARY_PATH="$<TARGET_FILE:oi_test_plugin_dep>")
endif()

# 测试相机驱动 acquire.test_pattern：不接相机也能连续出图，给 oi_cli live、oi_station 和界面的端到端测试用。
# 和 example_threshold 的副本一起放在 bin/test_plugins/（oi_station 只读一个插件目录），
# 不放进 bin/plugins/，也不随发行版。
if(OI_BUILD_PLUGINS)
  set(oi_test_plugins_dir ${CMAKE_BINARY_DIR}/bin/test_plugins)
  add_library(oi_plugin_test_pattern MODULE test_pattern/test_pattern_camera.cpp)
  target_link_libraries(oi_plugin_test_pattern PRIVATE oi::core)
  set_target_properties(oi_plugin_test_pattern PROPERTIES
    PREFIX ""
    SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}"
    LIBRARY_OUTPUT_DIRECTORY ${oi_test_plugins_dir}
    RUNTIME_OUTPUT_DIRECTORY ${oi_test_plugins_dir})
  foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${cfg} CFG)
    set_target_properties(oi_plugin_test_pattern PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY_${CFG} ${oi_test_plugins_dir}
      RUNTIME_OUTPUT_DIRECTORY_${CFG} ${oi_test_plugins_dir})
  endforeach()
  # 每次构建都比一下，example_threshold 重新编译过就再复制一次。
  add_custom_target(oi_test_plugins ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:oi_plugin_example_threshold> ${oi_test_plugins_dir}
    DEPENDS oi_plugin_test_pattern oi_plugin_example_threshold
    VERBATIM)

  add_executable(oi_test_pattern_tests test_pattern/test_test_pattern.cpp)
  target_link_libraries(oi_test_pattern_tests PRIVATE oi::core)
  add_dependencies(oi_test_pattern_tests oi_test_plugins)
  target_compile_definitions(oi_test_pattern_tests PRIVATE
    OI_TEST_PATTERN_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_pattern>")
  add_test(NAME oi_test_pattern_tests COMMAND oi_test_pattern_tests)
  set_tests_properties(oi_test_pattern_tests PROPERTIES TIMEOUT 60)
endif()

# 核心内部的 JSON 解析器（core/src/json.h 不是公开头文件，测试直接包含它）。
add_executable(oi_json_tests core/test_json.cpp)
target_link_libraries(oi_json_tests PRIVATE oi::core)
target_include_directories(oi_json_tests PRIVATE ${PROJECT_SOURCE_DIR}/core/src)
add_test(NAME oi_json_tests COMMAND oi_json_tests)

add_executable(oi_calibration_tests core/test_calibration.cpp)
target_link_libraries(oi_calibration_tests PRIVATE oi::core)
add_test(NAME oi_calibration_tests COMMAND oi_calibration_tests)

add_executable(oi_model_meta_tests core/test_model_meta.cpp)
target_link_libraries(oi_model_meta_tests PRIVATE oi::core)
target_compile_definitions(oi_model_meta_tests PRIVATE
  OI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
  OI_OCR_META_DIR="${PROJECT_SOURCE_DIR}/third_party/pp-ocrv6")
add_test(NAME oi_model_meta_tests COMMAND oi_model_meta_tests)

# 工位文件（oi/station.h）的解析。
add_executable(oi_station_tests core/test_station.cpp)
target_link_libraries(oi_station_tests PRIVATE oi::core)
add_test(NAME oi_station_tests COMMAND oi_station_tests)

add_executable(oi_flow_tests core/test_flow.cpp)
target_link_libraries(oi_flow_tests PRIVATE oi::core)
if(OI_BUILD_PLUGINS)
  add_dependencies(oi_flow_tests oi_plugin_example_threshold)
  target_compile_definitions(oi_flow_tests PRIVATE
    OI_TEST_PLUGIN_DIR="$<TARGET_FILE_DIR:oi_plugin_example_threshold>")
endif()
add_test(NAME oi_flow_tests COMMAND oi_flow_tests)

# TCP 封装（oi/net.h）：测试里用线程起回环服务器。
find_package(Threads REQUIRED)
add_executable(oi_net_tests core/test_net.cpp)
target_link_libraries(oi_net_tests PRIVATE oi::core Threads::Threads)
add_test(NAME oi_net_tests COMMAND oi_net_tests)

# oi/platform.h：按路径加载动态库、查模块路径、设置环境变量。用 example_threshold 插件当被加载的动态库。
add_executable(oi_platform_tests core/test_platform.cpp)
target_link_libraries(oi_platform_tests PRIVATE oi::core)
if(OI_BUILD_PLUGINS)
  add_dependencies(oi_platform_tests oi_plugin_example_threshold)
  target_compile_definitions(oi_platform_tests PRIVATE
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>")
endif()
if(MSVC)
  # 测试里用 std::getenv 读回环境变量，MSVC 会报 C4996。
  target_compile_definitions(oi_platform_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME oi_platform_tests COMMAND oi_platform_tests)
# 加载动态库出问题时可能卡住（例如系统弹出对话框），给个上限，免得 CI 一直等下去。
set_tests_properties(oi_platform_tests PROPERTIES TIMEOUT 120)

# ONNX Runtime 官方包：按推理后端插件的做法先关遥测、再按完整路径加载，检查能初始化。
if(TARGET oi::onnxruntime_headers)
  add_executable(oi_onnxruntime_runtime_tests onnxruntime/test_onnxruntime_runtime.cpp)
  target_link_libraries(oi_onnxruntime_runtime_tests PRIVATE oi::core oi::onnxruntime_headers)
  oi_copy_onnxruntime_runtime(oi_onnxruntime_runtime_tests)
  target_compile_definitions(oi_onnxruntime_runtime_tests PRIVATE
    OI_TEST_ONNXRUNTIME_DIR="$<TARGET_FILE_DIR:oi_onnxruntime_runtime_tests>/onnxruntime")
  if(MSVC)
    target_compile_definitions(oi_onnxruntime_runtime_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  add_test(NAME oi_onnxruntime_runtime_tests COMMAND oi_onnxruntime_runtime_tests)
  set_tests_properties(oi_onnxruntime_runtime_tests PROPERTIES TIMEOUT 120)
endif()

# OpenVINO（PyPI 上的官方 wheel）：按推理后端插件的做法只用 C 接口、按完整路径加载，
# 检查版本和 CPU 设备，并读一个中文路径下的小 ONNX 模型在 CPU 上推理一次。
if(TARGET oi::openvino_headers)
  add_executable(oi_openvino_runtime_tests openvino/test_openvino_runtime.cpp)
  target_link_libraries(oi_openvino_runtime_tests PRIVATE oi::core oi::openvino_headers)
  oi_copy_openvino_runtime(oi_openvino_runtime_tests)
  target_compile_definitions(oi_openvino_runtime_tests PRIVATE
    OI_TEST_OPENVINO_DIR="$<TARGET_FILE_DIR:oi_openvino_runtime_tests>/openvino")
  add_test(NAME oi_openvino_runtime_tests COMMAND oi_openvino_runtime_tests)
  set_tests_properties(oi_openvino_runtime_tests PROPERTIES TIMEOUT 120)
endif()

# OpenSSL（conda-forge 编好的包）：检查加载的就是这一份，用它在本机连一次 HTTPS，起一个带加密的 OPC UA 服务器。
if(TARGET oi::openssl AND TARGET oi_open62541)
  add_executable(oi_openssl_runtime_tests openssl/test_openssl_runtime.cpp)
  target_link_libraries(oi_openssl_runtime_tests PRIVATE oi_station_third_party oi_open62541)
  add_test(NAME oi_openssl_runtime_tests COMMAND oi_openssl_runtime_tests)
  set_tests_properties(oi_openssl_runtime_tests PROPERTIES TIMEOUT 120)
endif()

# Aravis（vcpkg 的 camera 特性）：检查版本、动态链接，并用 Aravis 自带的模拟相机取几帧。
if(TARGET oi::aravis)
  add_executable(oi_aravis_runtime_tests camera/test_aravis_runtime.cpp)
  target_link_libraries(oi_aravis_runtime_tests PRIVATE oi::core oi::aravis)
  add_test(NAME oi_aravis_runtime_tests COMMAND oi_aravis_runtime_tests)
  set_tests_properties(oi_aravis_runtime_tests PROPERTIES TIMEOUT 120)
endif()

# acquire.aravis 相机驱动插件测试：像素格式纯函数 + 模拟相机（Fake_1 与回环 GigE 模拟器）。
if(TARGET oi_plugin_acquire_aravis)
  add_executable(oi_acquire_aravis_tests plugins/test_acquire_aravis.cpp)
  target_link_libraries(oi_acquire_aravis_tests PRIVATE
    oi::core
    oi::camera_pixels
    oi::aravis
    Threads::Threads)
  add_dependencies(oi_acquire_aravis_tests oi_plugin_acquire_aravis)
  target_compile_definitions(oi_acquire_aravis_tests PRIVATE
    OI_ACQUIRE_ARAVIS_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_acquire_aravis>")
  add_test(NAME oi_acquire_aravis_tests COMMAND oi_acquire_aravis_tests)
  set_tests_properties(oi_acquire_aravis_tests PROPERTIES TIMEOUT 120)
endif()

# acquire.aravis 用 USB3 相机：真的插件和 Aravis，下面换成假的 libusb。假的和真的文件名一样，先加载它，
# 插件和 Aravis 就都用它，所以测试程序不能链接 Aravis、libusb。
if(TARGET oi_plugin_acquire_aravis AND OI_ARAVIS_USB)
  add_library(oi_fake_libusb SHARED plugins/fake_libusb.cpp)
  target_include_directories(oi_fake_libusb SYSTEM PRIVATE
    $<TARGET_PROPERTY:PkgConfig::OI_LIBUSB,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_features(oi_fake_libusb PRIVATE cxx_std_17)
  target_link_libraries(oi_fake_libusb PRIVATE Threads::Threads)
  set(oi_fake_libusb_dir ${CMAKE_BINARY_DIR}/bin/fake_libusb)
  set_target_properties(oi_fake_libusb PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS ON
    LIBRARY_OUTPUT_DIRECTORY ${oi_fake_libusb_dir}
    RUNTIME_OUTPUT_DIRECTORY ${oi_fake_libusb_dir})
  foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${cfg} CFG)
    set_target_properties(oi_fake_libusb PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY_${CFG} ${oi_fake_libusb_dir}
      RUNTIME_OUTPUT_DIRECTORY_${CFG} ${oi_fake_libusb_dir})
  endforeach()
  if(WIN32)
    set_target_properties(oi_fake_libusb PROPERTIES OUTPUT_NAME libusb-1.0)
  else()
    set_target_properties(oi_fake_libusb PROPERTIES OUTPUT_NAME usb-1.0 SOVERSION 0)
  endif()

  add_executable(oi_acquire_aravis_usb_tests plugins/test_acquire_aravis_usb.cpp)
  target_link_libraries(oi_acquire_aravis_usb_tests PRIVATE oi::core Threads::Threads)
  add_dependencies(oi_acquire_aravis_usb_tests oi_plugin_acquire_aravis oi_fake_libusb)
  target_compile_definitions(oi_acquire_aravis_usb_tests PRIVATE
    OI_FAKE_LIBUSB_PATH="$<TARGET_FILE:oi_fake_libusb>"
    OI_ACQUIRE_ARAVIS_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_acquire_aravis>")
  add_test(NAME oi_acquire_aravis_usb_tests COMMAND oi_acquire_aravis_usb_tests)
  set_tests_properties(oi_acquire_aravis_usb_tests PROPERTIES TIMEOUT 120)
  add_test(NAME oi_acquire_aravis_usb_busy COMMAND oi_acquire_aravis_usb_tests busy)
  set_tests_properties(oi_acquire_aravis_usb_busy PROPERTIES TIMEOUT 120 RUN_SERIAL TRUE)
endif()

# acquire.gentl：真的插件和 Aravis，相机厂商的驱动换成假的。假驱动和真的一样叫 .cti，测试把它复制成两份。
if(TARGET oi_plugin_acquire_gentl)
  add_library(oi_fake_gentl MODULE plugins/fake_gentl.cpp)
  target_include_directories(oi_fake_gentl PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../plugins/acquire_gentl)
  target_compile_features(oi_fake_gentl PRIVATE cxx_std_17)
  target_link_libraries(oi_fake_gentl PRIVATE Threads::Threads)
  set(oi_fake_gentl_dir ${CMAKE_BINARY_DIR}/bin/fake_gentl)
  set_target_properties(oi_fake_gentl PROPERTIES
    PREFIX ""
    SUFFIX ".cti"
    WINDOWS_EXPORT_ALL_SYMBOLS ON
    LIBRARY_OUTPUT_DIRECTORY ${oi_fake_gentl_dir})
  foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${cfg} CFG)
    set_target_properties(oi_fake_gentl PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY_${CFG} ${oi_fake_gentl_dir})
  endforeach()

  add_executable(oi_acquire_gentl_tests plugins/test_acquire_gentl.cpp)
  target_link_libraries(oi_acquire_gentl_tests PRIVATE oi::core Threads::Threads)
  add_dependencies(oi_acquire_gentl_tests
    oi_plugin_acquire_gentl oi_plugin_example_threshold oi_fake_gentl)
  target_compile_definitions(oi_acquire_gentl_tests PRIVATE
    OI_FAKE_GENTL_PATH="$<TARGET_FILE:oi_fake_gentl>"
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
    OI_ACQUIRE_GENTL_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_acquire_gentl>")
  add_test(NAME oi_acquire_gentl_tests COMMAND oi_acquire_gentl_tests)
  set_tests_properties(oi_acquire_gentl_tests PROPERTIES TIMEOUT 120)
endif()

# infer.onnxruntime 推理后端插件测试：运行时拼装 ONNX protobuf 字节写入中文临时目录。
if(TARGET oi_plugin_infer_onnxruntime)
  add_executable(oi_infer_onnxruntime_tests plugins/test_infer_onnxruntime.cpp)
  target_link_libraries(oi_infer_onnxruntime_tests PRIVATE oi::core)
  add_dependencies(oi_infer_onnxruntime_tests oi_plugin_infer_onnxruntime)
  target_compile_definitions(oi_infer_onnxruntime_tests PRIVATE
    OI_INFER_ONNXRUNTIME_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_infer_onnxruntime>")
  if(MSVC)
    target_compile_definitions(oi_infer_onnxruntime_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  add_test(NAME oi_infer_onnxruntime_tests COMMAND oi_infer_onnxruntime_tests)
  set_tests_properties(oi_infer_onnxruntime_tests PROPERTIES TIMEOUT 120)
endif()

# infer.openvino 推理后端插件测试：加载插件核对注册、优先级、推理与错误处理，
# 并通过 oi_infer_openvino_impl 白盒核对编译后模型的 INFERENCE_PRECISION_HINT=f32。
if(TARGET oi_plugin_infer_openvino)
  add_executable(oi_infer_openvino_tests plugins/test_infer_openvino.cpp)
  target_link_libraries(oi_infer_openvino_tests PRIVATE oi::core oi_infer_openvino_impl)
  add_dependencies(oi_infer_openvino_tests oi_plugin_infer_openvino)
  target_compile_definitions(oi_infer_openvino_tests PRIVATE
    OI_INFER_OPENVINO_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_infer_openvino>")
  if(TARGET oi_plugin_infer_onnxruntime)
    add_dependencies(oi_infer_openvino_tests oi_plugin_infer_onnxruntime)
    target_compile_definitions(oi_infer_openvino_tests PRIVATE
      OI_INFER_ONNXRUNTIME_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_infer_onnxruntime>")
  endif()
  add_test(NAME oi_infer_openvino_tests COMMAND oi_infer_openvino_tests)
  set_tests_properties(oi_infer_openvino_tests PROPERTIES TIMEOUT 120)
endif()

# infer.tensorrt 推理后端插件测试：用假的显卡接口，不需要 NVIDIA 显卡和运行库。
if(TARGET oi_infer_tensorrt_impl)
  add_executable(oi_infer_tensorrt_tests plugins/test_infer_tensorrt.cpp)
  target_link_libraries(oi_infer_tensorrt_tests PRIVATE oi::core oi_infer_tensorrt_impl)
  add_test(NAME oi_infer_tensorrt_tests COMMAND oi_infer_tensorrt_tests)
  set_tests_properties(oi_infer_tensorrt_tests PROPERTIES TIMEOUT 120)

  # 假的显卡驱动，放在单独的目录里。
  add_library(oi_fake_cuda MODULE plugins/fake_cuda.cpp)
  target_link_libraries(oi_fake_cuda PRIVATE oi::core)
  set(oi_fake_cuda_dir ${CMAKE_BINARY_DIR}/bin/fake_cuda)
  set_target_properties(oi_fake_cuda PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${oi_fake_cuda_dir}
    RUNTIME_OUTPUT_DIRECTORY ${oi_fake_cuda_dir})
  foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${cfg} CFG)
    set_target_properties(oi_fake_cuda PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY_${CFG} ${oi_fake_cuda_dir}
      RUNTIME_OUTPUT_DIRECTORY_${CFG} ${oi_fake_cuda_dir})
  endforeach()
  add_executable(oi_cuda_driver_tests plugins/test_cuda_driver.cpp)
  target_link_libraries(oi_cuda_driver_tests PRIVATE oi::core oi_infer_tensorrt_impl)
  add_dependencies(oi_cuda_driver_tests oi_fake_cuda oi_plugin_example_threshold)
  target_compile_definitions(oi_cuda_driver_tests PRIVATE
    OI_FAKE_CUDA_PATH="$<TARGET_FILE:oi_fake_cuda>"
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>")
  add_test(NAME oi_cuda_driver_tests COMMAND oi_cuda_driver_tests)
  set_tests_properties(oi_cuda_driver_tests PROPERTIES TIMEOUT 120)

  # 用 NVIDIA 开发包里的运行库编译模型，不需要显卡。
  if(TARGET oi_infer_tensorrt_runtime)
    add_executable(oi_trt_runtime_tests plugins/test_trt_runtime.cpp)
    target_link_libraries(oi_trt_runtime_tests PRIVATE oi::core oi_infer_tensorrt_runtime)
    add_dependencies(oi_trt_runtime_tests oi_fake_cuda)
    target_compile_definitions(oi_trt_runtime_tests PRIVATE
      OI_FAKE_CUDA_PATH="$<TARGET_FILE:oi_fake_cuda>"
      OI_TENSORRT_RUNTIME_DIR="${OI_TENSORRT_RUNTIME_DIR}")
    add_test(NAME oi_trt_runtime_tests COMMAND oi_trt_runtime_tests)
    set_tests_properties(oi_trt_runtime_tests PROPERTIES TIMEOUT 300)
  endif()
endif()

# calib.to_world 插件：只依赖核心，不带 OpenCV 也编译。
if(TARGET oi_plugin_calib_to_world)
  add_executable(oi_calib_to_world_tests plugins/test_calib_to_world.cpp)
  target_link_libraries(oi_calib_to_world_tests PRIVATE oi::core)
  add_dependencies(oi_calib_to_world_tests oi_plugin_calib_to_world)
  target_compile_definitions(oi_calib_to_world_tests PRIVATE
    OI_CALIB_TO_WORLD_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_calib_to_world>")
  add_test(NAME oi_calib_to_world_tests COMMAND oi_calib_to_world_tests)
endif()

# 插件只依赖核心。构建了命令行时，额外验证运行画面的总判定。
if(TARGET oi_plugin_judge_detections)
  add_executable(oi_judge_detections_tests plugins/test_judge_detections.cpp)
  target_link_libraries(oi_judge_detections_tests PRIVATE oi::core)
  if(TARGET oi_cli_live)
    target_link_libraries(oi_judge_detections_tests PRIVATE oi_cli_live)
    target_compile_definitions(oi_judge_detections_tests PRIVATE OI_TEST_LIVE)
  endif()
  add_dependencies(oi_judge_detections_tests oi_plugin_judge_detections)
  target_compile_definitions(oi_judge_detections_tests PRIVATE
    OI_JUDGE_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_judge_detections>")
  add_test(NAME oi_judge_detections_tests COMMAND oi_judge_detections_tests)
endif()

if(TARGET oi_plugin_judge_text)
  add_executable(oi_judge_text_tests plugins/test_judge_text.cpp)
  target_link_libraries(oi_judge_text_tests PRIVATE oi::core oi_text_rule)
  add_dependencies(oi_judge_text_tests oi_plugin_judge_text)
  target_compile_definitions(oi_judge_text_tests PRIVATE
    OI_JUDGE_TEXT_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_judge_text>")
  add_test(NAME oi_judge_text_tests COMMAND oi_judge_text_tests)
endif()

# measure_geometry 插件：只依赖核心，不带 OpenCV 也编译。
if(TARGET oi_plugin_measure_geometry)
  add_executable(oi_measure_geometry_tests plugins/test_measure_geometry.cpp)
  target_link_libraries(oi_measure_geometry_tests PRIVATE oi::core)
  add_dependencies(oi_measure_geometry_tests oi_plugin_measure_geometry)
  target_compile_definitions(oi_measure_geometry_tests PRIVATE
    OI_MEASURE_GEOMETRY_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_measure_geometry>")
  add_test(NAME oi_measure_geometry_tests COMMAND oi_measure_geometry_tests)
endif()

# io.modbus_tcp 插件：测试里用线程起一个模拟 PLC，不需要真的 PLC。流程测试还要用 example.threshold_count。
if(TARGET oi_plugin_io_modbus_tcp AND TARGET oi_plugin_example_threshold)
  add_executable(oi_io_modbus_tcp_tests plugins/test_io_modbus_tcp.cpp)
  target_link_libraries(oi_io_modbus_tcp_tests PRIVATE oi::core Threads::Threads)
  add_dependencies(oi_io_modbus_tcp_tests oi_plugin_io_modbus_tcp oi_plugin_example_threshold)
  target_compile_definitions(oi_io_modbus_tcp_tests PRIVATE
    OI_IO_MODBUS_TCP_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_io_modbus_tcp>"
    OI_EXAMPLE_THRESHOLD_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>")
  add_test(NAME oi_io_modbus_tcp_tests COMMAND oi_io_modbus_tcp_tests)
endif()

# 插件目录里每个算子给界面用的信息：中文名、side_effects、可选值和 init() 的检查一致。
# 读整个 bin/plugins/，所以依赖 oi_plugins（本次构建的全部插件）。
if(TARGET oi_plugin_example_threshold AND TARGET oi_plugins)
  add_executable(oi_plugin_ui_info_tests plugins/test_plugin_ui_info.cpp)
  target_link_libraries(oi_plugin_ui_info_tests PRIVATE oi::core)
  add_dependencies(oi_plugin_ui_info_tests oi_plugins)
  target_compile_definitions(oi_plugin_ui_info_tests PRIVATE
    OI_TEST_PLUGIN_DIR="$<TARGET_FILE_DIR:oi_plugin_example_threshold>")
  add_test(NAME oi_plugin_ui_info_tests COMMAND oi_plugin_ui_info_tests)
endif()

# 插件共用的稳健拟合代码（oi::geom_fit），不依赖 OpenCV。
if(TARGET oi::geom_fit)
  add_executable(oi_geom_fit_tests common/test_geom_fit.cpp)
  target_link_libraries(oi_geom_fit_tests PRIVATE oi::geom_fit)
  add_test(NAME oi_geom_fit_tests COMMAND oi_geom_fit_tests)
endif()

# 字模文件的读写（oi::ocr_font_file），不依赖 OpenCV。
add_executable(oi_ocr_font_file_tests common/test_ocr_font_file.cpp)
target_link_libraries(oi_ocr_font_file_tests PRIVATE oi::ocr_font_file)
add_test(NAME oi_ocr_font_file_tests COMMAND oi_ocr_font_file_tests)

# 检查 oi_add_third_party_library：noisy/ 里故意有警告，打开警告即错误时也必须能编译。
oi_add_third_party_library(oi_test_noisy_third_party
  SOURCES third_party_build/noisy/noisy.cpp
  INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/third_party_build/noisy)
add_executable(oi_third_party_build_tests third_party_build/test_third_party_build.cpp)
target_link_libraries(oi_third_party_build_tests PRIVATE oi_test_noisy_third_party)
add_test(NAME oi_third_party_build_tests COMMAND oi_third_party_build_tests)

# 只有打开 OI_WITH_OPENCV 时才编译 OpenCV 相关测试。
if(TARGET oi::cv_bridge)
  add_executable(oi_cv_bridge_tests opencv/test_cv_bridge.cpp)
  target_link_libraries(oi_cv_bridge_tests PRIVATE oi::cv_bridge opencv_imgproc opencv_calib3d)
  add_test(NAME oi_cv_bridge_tests COMMAND oi_cv_bridge_tests)

  add_executable(oi_cv_imgio_tests opencv/test_cv_imgio.cpp)
  target_link_libraries(oi_cv_imgio_tests PRIVATE oi::cv_imgio)
  add_test(NAME oi_cv_imgio_tests COMMAND oi_cv_imgio_tests)

  # 标定换算和 OpenCV 的 projectPoints 对拍。
  add_executable(oi_calibration_cv_tests opencv/test_calibration_cv.cpp)
  target_link_libraries(oi_calibration_cv_tests PRIVATE oi::core opencv_calib3d)
  add_test(NAME oi_calibration_cv_tests COMMAND oi_calibration_cv_tests)
endif()

if(TARGET oi::model_input)
  add_executable(oi_model_input_tests opencv/test_model_input.cpp)
  target_link_libraries(oi_model_input_tests PRIVATE oi::model_input)
  add_test(NAME oi_model_input_tests COMMAND oi_model_input_tests)
endif()

if(TARGET oi::eigen)
  add_executable(oi_eigen_tests eigen/test_eigen.cpp)
  target_link_libraries(oi_eigen_tests PRIVATE oi::eigen)
  add_test(NAME oi_eigen_tests COMMAND oi_eigen_tests)
endif()

# 插件共用的一维边缘提取核心（oi::edge_core），依赖 OpenCV。
if(TARGET oi::edge_core AND TARGET oi_plugin_measure_caliper)
  add_executable(oi_edge_core_tests common/test_edge_core.cpp)
  target_link_libraries(oi_edge_core_tests PRIVATE oi::edge_core)
  add_dependencies(oi_edge_core_tests oi_plugin_measure_caliper)
  target_compile_definitions(oi_edge_core_tests PRIVATE
    OI_CALIPER_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_measure_caliper>")
  add_test(NAME oi_edge_core_tests COMMAND oi_edge_core_tests)
endif()

if(TARGET oi_plugin_locate_shape_match)
  add_executable(oi_shape_match_tests opencv/test_shape_match.cpp)
  target_link_libraries(oi_shape_match_tests PRIVATE oi::core oi::cv_bridge oi::cv_imgio opencv_imgproc)
  add_dependencies(oi_shape_match_tests oi_plugin_locate_shape_match)
  target_compile_definitions(oi_shape_match_tests PRIVATE
    OI_SHAPE_MATCH_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_locate_shape_match>")
  add_test(NAME oi_shape_match_tests COMMAND oi_shape_match_tests)

  add_executable(oi_sbm_edge_scene_tests opencv/test_sbm_edge_scene.cpp)
  target_link_libraries(oi_sbm_edge_scene_tests PRIVATE oi_shape_based_matching_tp)
  add_test(NAME oi_sbm_edge_scene_tests COMMAND oi_sbm_edge_scene_tests)

  # 性能基准程序：手动运行以评估大图耗时与内存，不加入 ctest（CI 不执行）。
  add_executable(oi_shape_match_bench opencv/bench_shape_match.cpp)
  target_link_libraries(oi_shape_match_bench PRIVATE oi::core oi::cv_bridge oi::cv_imgio)
  add_dependencies(oi_shape_match_bench oi_plugin_locate_shape_match)
  target_compile_definitions(oi_shape_match_bench PRIVATE
    OI_SHAPE_MATCH_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_locate_shape_match>")
endif()

if(TARGET oi_plugin_measure_caliper)
  add_executable(oi_caliper_tests opencv/test_caliper.cpp)
  target_link_libraries(oi_caliper_tests PRIVATE oi::core oi::cv_bridge)
  add_dependencies(oi_caliper_tests oi_plugin_measure_caliper)
  target_compile_definitions(oi_caliper_tests PRIVATE
    OI_CALIPER_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_measure_caliper>")
  add_test(NAME oi_caliper_tests COMMAND oi_caliper_tests)
endif()

if(TARGET oi_plugin_measure_fit)
  add_executable(oi_measure_fit_tests opencv/test_measure_fit.cpp)
  target_link_libraries(oi_measure_fit_tests PRIVATE oi::core oi::geom_fit)
  add_dependencies(oi_measure_fit_tests oi_plugin_measure_fit)
  target_compile_definitions(oi_measure_fit_tests PRIVATE
    OI_MEASURE_FIT_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_measure_fit>")
  add_test(NAME oi_measure_fit_tests COMMAND oi_measure_fit_tests)
endif()

if(TARGET oi_plugin_detect_rf_detr)
  add_executable(oi_detect_rf_detr_tests opencv/test_detect_rf_detr.cpp)
  target_link_libraries(oi_detect_rf_detr_tests PRIVATE oi::core oi::cv_bridge opencv_imgproc)
  add_dependencies(oi_detect_rf_detr_tests oi_plugin_detect_rf_detr)
  target_compile_definitions(oi_detect_rf_detr_tests PRIVATE
    OI_DETECT_RF_DETR_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_detect_rf_detr>")
  add_test(NAME oi_detect_rf_detr_tests COMMAND oi_detect_rf_detr_tests)

  add_executable(oi_segment_rf_detr_tests opencv/test_segment_rf_detr.cpp)
  target_link_libraries(oi_segment_rf_detr_tests PRIVATE oi::core oi::cv_bridge opencv_imgproc)
  add_dependencies(oi_segment_rf_detr_tests oi_plugin_detect_rf_detr)
  target_compile_definitions(oi_segment_rf_detr_tests PRIVATE
    OI_DETECT_RF_DETR_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_detect_rf_detr>")
  add_test(NAME oi_segment_rf_detr_tests COMMAND oi_segment_rf_detr_tests)
endif()

if(TARGET oi_plugin_anomaly_dinomaly)
  add_executable(oi_anomaly_dinomaly_tests opencv/test_anomaly_dinomaly.cpp)
  target_link_libraries(oi_anomaly_dinomaly_tests PRIVATE oi::core oi::cv_bridge opencv_imgproc)
  add_dependencies(oi_anomaly_dinomaly_tests oi_plugin_anomaly_dinomaly)
  target_compile_definitions(oi_anomaly_dinomaly_tests PRIVATE
    OI_ANOMALY_DINOMALY_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_anomaly_dinomaly>")
  add_test(NAME oi_anomaly_dinomaly_tests COMMAND oi_anomaly_dinomaly_tests)
endif()

if(TARGET oi_plugin_read_ocr)
  add_executable(oi_read_ocr_tests opencv/test_read_ocr.cpp)
  target_link_libraries(oi_read_ocr_tests PRIVATE oi::core oi::cv_bridge opencv_imgproc)
  add_dependencies(oi_read_ocr_tests oi_plugin_read_ocr)
  target_compile_definitions(oi_read_ocr_tests PRIVATE
    OI_READ_OCR_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_read_ocr>")
  add_test(NAME oi_read_ocr_tests COMMAND oi_read_ocr_tests)
endif()

if(TARGET oi_code_reader)
  add_executable(oi_code_reader_tests opencv/test_code_reader.cpp)
  target_link_libraries(oi_code_reader_tests PRIVATE oi_code_reader opencv_imgproc)
  add_test(NAME oi_code_reader_tests COMMAND oi_code_reader_tests)
endif()

if(TARGET oi_plugin_read_code)
  add_executable(oi_read_code_tests opencv/test_read_code.cpp)
  target_link_libraries(oi_read_code_tests PRIVATE oi::core oi::cv_bridge opencv_imgproc)
  add_dependencies(oi_read_code_tests oi_plugin_read_code)
  target_compile_definitions(oi_read_code_tests PRIVATE
    OI_READ_CODE_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_read_code>")
  add_test(NAME oi_read_code_tests COMMAND oi_read_code_tests)
endif()

if(TARGET oi_plugin_read_ocr_font)
  add_executable(oi_read_ocr_font_tests opencv/test_read_ocr_font.cpp)
  target_link_libraries(oi_read_ocr_font_tests PRIVATE oi::core oi::cv_bridge opencv_imgproc)
  add_dependencies(oi_read_ocr_font_tests oi_plugin_read_ocr_font)
  target_compile_definitions(oi_read_ocr_font_tests PRIVATE
    OI_READ_OCR_FONT_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_read_ocr_font>")
  add_test(NAME oi_read_ocr_font_tests COMMAND oi_read_ocr_font_tests)
endif()

# oi_cli：PGM/PPM 读取和 bench 统计的单元测试，以及用示例插件跑 oi_cli run/bench（检查退出码和输出）。
if(TARGET oi_cli_netpbm)
  add_executable(oi_netpbm_tests cli/test_netpbm.cpp)
  target_link_libraries(oi_netpbm_tests PRIVATE oi_cli_netpbm)
  add_test(NAME oi_netpbm_tests COMMAND oi_netpbm_tests)
endif()

if(TARGET oi_cli_bench_stats)
  add_executable(oi_bench_stats_tests cli/test_bench_stats.cpp)
  target_link_libraries(oi_bench_stats_tests PRIVATE oi_cli_bench_stats)
  add_test(NAME oi_bench_stats_tests COMMAND oi_bench_stats_tests)
endif()

if(TARGET oi_cli_camera_utils)
  add_executable(oi_camera_grab_utils_tests cli/test_camera_grab_utils.cpp)
  target_link_libraries(oi_camera_grab_utils_tests PRIVATE oi_cli_camera_utils)
  add_test(NAME oi_camera_grab_utils_tests COMMAND oi_camera_grab_utils_tests)
endif()

if(TARGET oi_cli_live)
  add_executable(oi_live_saver_tests cli/test_live_saver.cpp)
  target_link_libraries(oi_live_saver_tests PRIVATE oi_cli_live Threads::Threads)
  add_test(NAME oi_live_saver_tests COMMAND oi_live_saver_tests)
  set_tests_properties(oi_live_saver_tests PROPERTIES TIMEOUT 60)

  add_executable(oi_live_printer_tests cli/test_live_printer.cpp)
  target_link_libraries(oi_live_printer_tests PRIVATE oi_cli_live Threads::Threads)
  add_test(NAME oi_live_printer_tests COMMAND oi_live_printer_tests)
  set_tests_properties(oi_live_printer_tests PROPERTIES TIMEOUT 60)

  add_executable(oi_live_multi_camera_tests cli/test_live_multi_camera.cpp cli/fake_cameras.cpp)
  target_link_libraries(oi_live_multi_camera_tests PRIVATE oi_cli_live Threads::Threads)
  add_test(NAME oi_live_multi_camera_tests COMMAND oi_live_multi_camera_tests)
  set_tests_properties(oi_live_multi_camera_tests PROPERTIES TIMEOUT 30)

  add_executable(oi_camera_set_tests cli/test_camera_set.cpp cli/fake_cameras.cpp)
  target_link_libraries(oi_camera_set_tests PRIVATE oi_cli_live Threads::Threads)
  add_test(NAME oi_camera_set_tests COMMAND oi_camera_set_tests)
  set_tests_properties(oi_camera_set_tests PROPERTIES TIMEOUT 20)

  add_executable(oi_live_trigger_tests cli/test_live_trigger.cpp)
  target_link_libraries(oi_live_trigger_tests PRIVATE oi_cli_live Threads::Threads)
  add_test(NAME oi_live_trigger_tests COMMAND oi_live_trigger_tests)
  set_tests_properties(oi_live_trigger_tests PROPERTIES TIMEOUT 120)

  add_executable(oi_live_swap_tests cli/test_live_swap.cpp)
  target_link_libraries(oi_live_swap_tests PRIVATE oi_cli_live Threads::Threads)
  add_test(NAME oi_live_swap_tests COMMAND oi_live_swap_tests)
  set_tests_properties(oi_live_swap_tests PROPERTIES TIMEOUT 120)
endif()

if(TARGET oi_cli_live AND TARGET oi_plugin_example_threshold)
  add_executable(oi_live_runner_tests cli/test_live_runner.cpp)
  target_link_libraries(oi_live_runner_tests PRIVATE oi_cli_live Threads::Threads)
  add_dependencies(oi_live_runner_tests oi_plugin_example_threshold)
  target_compile_definitions(oi_live_runner_tests PRIVATE
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
    OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
  add_test(NAME oi_live_runner_tests COMMAND oi_live_runner_tests)
  set_tests_properties(oi_live_runner_tests PROPERTIES TIMEOUT 120)
endif()

# oi_cli calibrate：用合成的棋盘格图片标定并检查精度（只在带 OpenCV 时编译）。
if(TARGET oi_cli_calibrate)
  add_executable(oi_calibrate_tests opencv/test_calibrate.cpp)
  target_link_libraries(oi_calibrate_tests PRIVATE oi_cli_calibrate)
  add_test(NAME oi_calibrate_tests COMMAND oi_calibrate_tests)
endif()

if(TARGET oi_cli AND TARGET oi_plugin_example_threshold)
  set(oi_cli_data ${CMAKE_CURRENT_SOURCE_DIR}/data/cli)
  # 把流程和图片复制到构建目录下的中文目录，检查中文路径（Windows 上靠 oi_cli.manifest）。
  set(oi_cli_cn_dir "${CMAKE_CURRENT_BINARY_DIR}/命令行测试")
  configure_file(${oi_cli_data}/count_bright.json "${oi_cli_cn_dir}/亮点计数.json" COPYONLY)
  configure_file(${oi_cli_data}/bright6.pgm "${oi_cli_cn_dir}/图片.pgm" COPYONLY)

  # oi_add_cli_test(<名称> <流程> <图片> <期望退出码> ["-DEXPECT_STDOUT=<正则>"] ["-DEXPECT_STDERR=<正则>"])
  function(oi_add_cli_test name flow image expect_rc)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DFLOW=${flow}"
      "-DIMAGE=${image}"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_example_threshold>"
      "-DEXPECT_RC=${expect_rc}"
      ${ARGN}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
  endfunction()

  oi_add_cli_test(oi_cli_run_pass ${oi_cli_data}/count_bright.json ${oi_cli_data}/bright6.pgm 0
    "-DEXPECT_STDOUT=count.measurements: 1 measurement.*bright_pixels = 6 px .0, 10. PASS.*verdict: PASS")
  oi_add_cli_test(oi_cli_run_fail ${oi_cli_data}/count_bright_strict.json ${oi_cli_data}/bright6.pgm 2
    "-DEXPECT_STDOUT=bright_pixels = 6 px .0, 5. FAIL.*verdict: FAIL")
  oi_add_cli_test(oi_cli_run_missing_flow ${oi_cli_data}/no_such_flow.json ${oi_cli_data}/bright6.pgm 1
    "-DEXPECT_STDERR=cannot open flow file")
  oi_add_cli_test(oi_cli_run_missing_image ${oi_cli_data}/count_bright.json ${oi_cli_data}/no_such_image.pgm 1
    "-DEXPECT_STDERR=cannot open image file")
  oi_add_cli_test(oi_cli_run_chinese_path "${oi_cli_cn_dir}/亮点计数.json" "${oi_cli_cn_dir}/图片.pgm" 0
    "-DEXPECT_STDOUT=verdict: PASS")
  # Python 算子：流程文件旁边 python/ 里的脚本。放在编译目录里，跑的时候要在 python/ 里建工作目录和日志。
  set(oi_python_data ${CMAKE_CURRENT_SOURCE_DIR}/data/python)
  configure_file(${oi_python_data}/brightness.json "${oi_cli_cn_dir}/脚本/flow.json" COPYONLY)
  configure_file(${oi_python_data}/brightness.py "${oi_cli_cn_dir}/脚本/python/brightness.py" COPYONLY)
  if(OI_TEST_PYTHON OR OI_WITH_PYTHON)
    # OI_WITH_PYTHON=ON 时不写 --python：要能找到自己旁边的运行环境。
    set(oi_cli_python)
    if(NOT OI_WITH_PYTHON)
      set(oi_cli_python "--python|${OI_TEST_PYTHON}|")
    endif()
    oi_add_cli_test(oi_cli_run_python "${oi_cli_cn_dir}/脚本/flow.json" ${oi_cli_data}/bright6.pgm 0
      "-DEXTRA_ARGS=${oi_cli_python}--python-dir|${oi_cli_cn_dir}/脚本/python"
      "-DEXPECT_STDOUT=gray.measurements: 1 measurement.*mean = [0-9.]+  .-inf, 100. PASS.*verdict: PASS")
    add_test(NAME oi_cli_list_python COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>" -DMODE=list
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_example_threshold>"
      "-DEXTRA_ARGS=${oi_cli_python}--python-dir|${oi_cli_cn_dir}/脚本/python" -DEXPECT_RC=0
      "-DEXPECT_STDOUT=python.brightness  1.0.0.*LicenseRef-User-Script.*平均亮度.*timeout_ms: int = 2000"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
  endif()
  # 没有这个 Python：说清楚，别的算子照常。
  oi_add_cli_test(oi_cli_run_no_python "${oi_cli_cn_dir}/脚本/flow.json" ${oi_cli_data}/bright6.pgm 1
    "-DEXTRA_ARGS=--python|/no/such/python"
    "-DEXPECT_STDERR=Python operators are not installed.*unknown operator .python.brightness")
  # 标准输出写不进去时要报错，不能还返回 0。/dev/full 只有 Linux 有，写它总是报磁盘已满。
  if(EXISTS /dev/full)
    add_test(NAME oi_cli_run_stdout_full COMMAND sh -c
      "err=$(\"$0\" run \"$1\" \"$2\" --plugins \"$3\" 2>&1 >/dev/full); rc=$?; echo \"rc=$rc $err\"; [ $rc -eq 1 ] && [ \"$err\" = 'error: cannot write to standard output' ]"
      $<TARGET_FILE:oi_cli> ${oi_cli_data}/count_bright.json ${oi_cli_data}/bright6.pgm
      $<TARGET_FILE_DIR:oi_plugin_example_threshold>)
  endif()

  # 卡尺找边 → calib.to_world 换算成毫米：边在 x = 30.5，标定为 0.5 mm/像素、原点在 (31.5, 15.5)，
  # 所以是 (-0.5, 0) mm。标定文件按流程文件所在目录的相对路径找到。
  if(TARGET oi_plugin_measure_caliper AND TARGET oi_plugin_calib_to_world)
    oi_add_cli_test(oi_cli_run_caliper_mm ${oi_cli_data}/caliper_mm.json ${oi_cli_data}/step64.pgm 0
      "-DEXPECT_STDOUT=edge_x = -1.5 px.*x=30.500 y=15.500 x_mm=-0.5000 y_mm=-?0.0000 ")
  endif()

  # 卡尺带 calibration_path 直接输出毫米：中心 (32, 15.5)，边在 x = 30.5 -> edge_x = -0.75 mm，
  # 边缘点毫米坐标 (-0.5, 0)。
  if(TARGET oi_plugin_measure_caliper)
    oi_add_cli_test(oi_cli_run_caliper_direct_mm ${oi_cli_data}/caliper_direct_mm.json
      ${oi_cli_data}/step64.pgm 0
      "-DEXPECT_STDOUT=edge_x = -0.75 mm.*x=30.500 y=15.500 x_mm=-0.5000 y_mm=-?0.0000 ")
  endif()

  # 找圆测直径示例：合成亮盘圆心 (64.25, 64.75)、半径 32.5 px（直径 65.0 px），公差 [64.5, 65.5]。
  # 找线测宽度示例：合成 5° 倾斜亮带真值宽度 40.6 px，上下两条边经 measure.distance_line_line 测宽，公差 [40.3, 40.9]。
  if(TARGET oi_plugin_measure_fit)
    oi_add_cli_test(oi_cli_run_find_circle ${oi_cli_data}/find_circle.json
      ${oi_cli_data}/circle128.pgm 0
      "-DEXPECT_STDOUT=center=.64\\.2[456][0-9], 64\\.7[456][0-9]. r=32\\.(49|50)[0-9].*diameter = (64\\.9[89]|65\\.0[01])[0-9]* px .64.5, 65.5. PASS.*verdict: PASS")
    oi_add_cli_test(oi_cli_run_find_line_width ${oi_cli_data}/find_line_width.json
      ${oi_cli_data}/bar160.pgm 0
      "-DEXPECT_STDOUT=top_edge\\.lines: 1 line.*bottom_edge\\.lines: 1 line.*width = 40\\.(5[89]|6[012])[0-9]* px .40.3, 40.9. PASS.*verdict: PASS")
  endif()

  # 列算子时列出参数：类型、默认值、范围、单位、可选值、advanced 和中文名。io.modbus_tcp 不带 OpenCV 也编译。
  if(TARGET oi_plugin_io_modbus_tcp)
    add_test(NAME oi_cli_list_params COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=list"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_example_threshold>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=example\\.threshold_count  .*    label: .*    threshold: int = 128, range \\[0, 255\\]  .*io\\.modbus_tcp  .*    side effects: not run when trying a flow.*    value_type: string = .float32., one of float32\\|int32  .*    timeout_ms: int = 1000, range \\[1, 60000\\], unit ms, advanced  "
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
  endif()

  if(TARGET oi_plugin_infer_onnxruntime)
    add_test(NAME oi_cli_list_onnxruntime COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=list"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_infer_onnxruntime>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=infer\\.onnxruntime[ ]+0\\.1\\.0[ ]+priority=100[ ]+available"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_list_onnxruntime PROPERTIES TIMEOUT 120)
  endif()

  if(TARGET oi_plugin_infer_openvino)
    add_test(NAME oi_cli_list_openvino COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=list"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_infer_openvino>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=infer\\.openvino[ ]+0\\.1\\.0[ ]+priority=200[ ]+available"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_list_openvino PROPERTIES TIMEOUT 120)
  endif()

  # oi_cli cameras / grab：用模拟相机 Fake_1 检查列驱动、抓 3 帧存 PNG、U16 16 位 PNG（中文目录）与出错退出码。
  if(TARGET oi_plugin_acquire_aravis)
    set(oi_cli_grab_dir "${CMAKE_CURRENT_BINARY_DIR}/cli_grab_fake")
    set(oi_cli_grab_u16_dir "${CMAKE_CURRENT_BINARY_DIR}/相机抓图_U16")
    set(oi_cli_grab_err_dir "${CMAKE_CURRENT_BINARY_DIR}/cli_grab_error")

    add_test(NAME oi_cli_cameras COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DSUBCMD=cameras"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=acquire\\.aravis[ ]+0\\.3\\.0[ ]+available"
      "-DFORBID_STDOUT=Fake_"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_camera.cmake)
    set_tests_properties(oi_cli_cameras PROPERTIES TIMEOUT 120)

    # 没装厂商的驱动时 acquire.gentl 显示不可用，不算出错；有一个坏的 .cti 时说明是哪个，别的驱动照样列。
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/gentl_none/readme.txt" "no producer here")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/gentl_broken/broken.cti" "not a library")
    add_test(NAME oi_cli_cameras_gentl_none COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DSUBCMD=cameras"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_gentl>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=acquire\\.gentl[ ]+0\\.1\\.0[ ]+unavailable"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_camera.cmake)
    set_tests_properties(oi_cli_cameras_gentl_none PROPERTIES TIMEOUT 120
      ENVIRONMENT "OI_GENTL_PATH=${CMAKE_CURRENT_BINARY_DIR}/gentl_none")
    add_test(NAME oi_cli_cameras_gentl_broken COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DSUBCMD=cameras"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_gentl>"
      "-DEXPECT_RC=1"
      "-DEXPECT_STDOUT=acquire\\.aravis.*acquire\\.gentl[ ]+0\\.1\\.0[ ]+available"
      "-DEXPECT_STDERR=acquire\\.gentl: enumerate failed: broken\\.cti: "
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_camera.cmake)
    set_tests_properties(oi_cli_cameras_gentl_broken PROPERTIES TIMEOUT 120
      ENVIRONMENT "OI_GENTL_PATH=${CMAKE_CURRENT_BINARY_DIR}/gentl_broken")

    add_test(NAME oi_cli_grab_fake COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DSUBCMD=grab"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DARGS=--driver|acquire.aravis|--camera|Fake_1|--feature|Width=64|--feature|Height=48|--feature|PixelFormat=Mono8|--feature|AcquisitionFramePeriod=5000|--count|3|--out|${oi_cli_grab_dir}"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=frame [0-9]+: 64x48, 1 channel\\(s\\), U8, interval=-.*frame [0-9]+: 64x48, 1 channel\\(s\\), U8, interval=[0-9]+\\.[0-9]+ ms.*grabbed 3 frame\\(s\\), dropped: 0"
      "-DOUT_DIR=${oi_cli_grab_dir}"
      "-DEXPECT_PNG_COUNT=3"
      "-DEXPECT_PNG_BIT_DEPTH=8"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_camera.cmake)
    set_tests_properties(oi_cli_grab_fake PROPERTIES TIMEOUT 120)

    add_test(NAME oi_cli_grab_fake_u16_cn COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DSUBCMD=grab"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DARGS=--driver|acquire.aravis|--camera|Fake_1|--feature|Width=64|--feature|Height=48|--feature|PixelFormat=Mono16|--trigger|software|--timeout|2000|--count|1|--out|${oi_cli_grab_u16_dir}"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=frame [0-9]+: 64x48, 1 channel\\(s\\), U16, interval=-.*grabbed 1 frame\\(s\\), dropped: 0"
      "-DOUT_DIR=${oi_cli_grab_u16_dir}"
      "-DEXPECT_PNG_COUNT=1"
      "-DEXPECT_PNG_BIT_DEPTH=16"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_camera.cmake)
    set_tests_properties(oi_cli_grab_fake_u16_cn PROPERTIES TIMEOUT 120)

    add_test(NAME oi_cli_grab_error COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DSUBCMD=grab"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DARGS=--driver|acquire.aravis|--camera|NoSuchCamera_CLI_999|--out|${oi_cli_grab_err_dir}"
      "-DEXPECT_RC=1"
      "-DEXPECT_STDERR=error:"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_camera.cmake)
    set_tests_properties(oi_cli_grab_error PROPERTIES TIMEOUT 120)

    # oi_cli live：用模拟相机 Fake_1 与 example.threshold_count 检查连续运行、出错退出码及存图（ng / all / max_files）。
    add_test(NAME oi_cli_live_fake COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=live"
      "-DSTATION=${oi_cli_data}/live_fake.json"
      "-DEXTRA_ARGS=--cycles|3|--stats-interval|0"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=\\[sim\\] #1 frame [0-9]+.*\\[sim\\] #2 frame [0-9]+.*\\[sim\\] #3 frame [0-9]+.*stats \\(total\\):.*\\[sim\\].*cycles=3"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_live_fake PROPERTIES TIMEOUT 120)

    add_test(NAME oi_cli_live_missing_flow COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=live"
      "-DSTATION=${oi_cli_data}/live_missing_flow.json"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DEXPECT_RC=1"
      "-DEXPECT_STDERR=broken.*cannot open flow file"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_live_missing_flow PROPERTIES TIMEOUT 120)

    set(oi_cli_live_save_root "${CMAKE_CURRENT_BINARY_DIR}/cli_live_save")
    configure_file(${oi_cli_data}/count_bright.json "${oi_cli_live_save_root}/count_bright.json" COPYONLY)
    file(WRITE "${oi_cli_live_save_root}/count_bright_pass.json"
      "{\n"
      "  \"format\": \"openinspect.flow\",\n"
      "  \"version\": 1,\n"
      "  \"inputs\": [{\"name\": \"image\", \"type\": \"Image\"}],\n"
      "  \"nodes\": [{\"id\": \"count\", \"op\": \"example.threshold_count\", \"params\": {\"threshold\": 255, \"max_count\": 10}, \"inputs\": {\"image\": \"input.image\"}}],\n"
      "  \"outputs\": [\"count.measurements\"]\n"
      "}\n")
    file(WRITE "${oi_cli_live_save_root}/live_save_ng_fail.json"
      "{\n"
      "  \"format\": \"openinspect.station\", \"version\": 1,\n"
      "  \"stations\": [{\n"
      "    \"id\": \"sim_ng\", \"flow\": \"count_bright.json\",\n"
      "    \"cameras\": [{\"input\": \"image\", \"driver\": \"acquire.aravis\", \"id\": \"Fake_1\",\n"
      "      \"features\": [{\"name\": \"Width\", \"value\": \"64\"}, {\"name\": \"Height\", \"value\": \"48\"}, {\"name\": \"PixelFormat\", \"value\": \"Mono8\"}, {\"name\": \"AcquisitionFramePeriod\", \"value\": \"5000\"}]}],\n"
      "    \"save_images\": {\"when\": \"ng\", \"dir\": \"ng_fail_shots\", \"max_files\": 10}\n"
      "  }]\n"
      "}\n")
    file(WRITE "${oi_cli_live_save_root}/live_save_ng_pass.json"
      "{\n"
      "  \"format\": \"openinspect.station\", \"version\": 1,\n"
      "  \"stations\": [{\n"
      "    \"id\": \"sim_ok\", \"flow\": \"count_bright_pass.json\",\n"
      "    \"cameras\": [{\"input\": \"image\", \"driver\": \"acquire.aravis\", \"id\": \"Fake_1\",\n"
      "      \"features\": [{\"name\": \"Width\", \"value\": \"64\"}, {\"name\": \"Height\", \"value\": \"48\"}, {\"name\": \"PixelFormat\", \"value\": \"Mono8\"}, {\"name\": \"AcquisitionFramePeriod\", \"value\": \"5000\"}]}],\n"
      "    \"save_images\": {\"when\": \"ng\", \"dir\": \"ng_pass_shots\", \"max_files\": 10}\n"
      "  }]\n"
      "}\n")
    file(WRITE "${oi_cli_live_save_root}/live_save_all_max2.json"
      "{\n"
      "  \"format\": \"openinspect.station\", \"version\": 1,\n"
      "  \"stations\": [{\n"
      "    \"id\": \"sim_all\", \"flow\": \"count_bright.json\",\n"
      "    \"cameras\": [{\"input\": \"image\", \"driver\": \"acquire.aravis\", \"id\": \"Fake_1\",\n"
      "      \"features\": [{\"name\": \"Width\", \"value\": \"64\"}, {\"name\": \"Height\", \"value\": \"48\"}, {\"name\": \"PixelFormat\", \"value\": \"Mono8\"}, {\"name\": \"AcquisitionFramePeriod\", \"value\": \"5000\"}]}],\n"
      "    \"save_images\": {\"when\": \"all\", \"dir\": \"存图轮转_max2\", \"max_files\": 2}\n"
      "  }]\n"
      "}\n")

    add_test(NAME oi_cli_live_save_ng_fail COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=live"
      "-DSTATION=${oi_cli_live_save_root}/live_save_ng_fail.json"
      "-DEXTRA_ARGS=--cycles|3|--stats-interval|0|--quiet"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=stats \\(total\\):.*\\[sim_ng\\].*cycles=3.*FAIL=3.*saved=3 \\(drop=0\\)"
      "-DSAVE_DIR=${oi_cli_live_save_root}/ng_fail_shots"
      "-DEXPECT_LIVE_PNG_COUNT=3"
      "-DEXPECT_PNG_BIT_DEPTH=8"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_live_save_ng_fail PROPERTIES TIMEOUT 120)

    add_test(NAME oi_cli_live_save_ng_pass COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=live"
      "-DSTATION=${oi_cli_live_save_root}/live_save_ng_pass.json"
      "-DEXTRA_ARGS=--cycles|3|--stats-interval|0|--quiet"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=stats \\(total\\):.*\\[sim_ok\\].*cycles=3.*PASS=3.*saved=0 \\(drop=0\\)"
      "-DSAVE_DIR=${oi_cli_live_save_root}/ng_pass_shots"
      "-DEXPECT_LIVE_PNG_COUNT=0"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_live_save_ng_pass PROPERTIES TIMEOUT 120)

    add_test(NAME oi_cli_live_save_all_max2 COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=live"
      "-DSTATION=${oi_cli_live_save_root}/live_save_all_max2.json"
      "-DEXTRA_ARGS=--cycles|5|--stats-interval|0"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_acquire_aravis>"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=stats \\(total\\):.*\\[sim_all\\].*cycles=5.*saved=5 \\(drop=0\\)"
      "-DSAVE_DIR=${oi_cli_live_save_root}/存图轮转_max2"
      "-DSEED_FILES=keep.txt|other.png"
      "-DEXPECT_LIVE_PNG_COUNT=2"
      "-DEXPECT_PNG_BIT_DEPTH=8"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_live_save_all_max2 PROPERTIES TIMEOUT 120)
  endif()

  # oi_cli live 用测试相机 acquire.test_pattern 连续跑 8 次：帧号从 1 连续，亮块平时 3×3
  # （9 个亮像素，PASS），第 4、8 帧是 4×4（16 个，FAIL）。不需要 Aravis。
  if(TARGET oi_plugin_test_pattern)
    add_test(NAME oi_cli_live_test_pattern COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DMODE=live"
      "-DSTATION=${oi_cli_data}/live_test_pattern.json"
      "-DEXTRA_ARGS=--cycles|8|--stats-interval|0"
      "-DPLUGINS=${oi_test_plugins_dir}"
      "-DEXPECT_RC=0"
      "-DEXPECT_STDOUT=\\[pattern\\] #1 frame 1 PASS.*#4 frame 4 FAIL.*#8 frame 8 FAIL.*stats \\(total\\):.*cycles=8 \\(PASS=6 FAIL=2 NONE=0 ERROR=0\\).*dropped=0 "
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli.cmake)
    set_tests_properties(oi_cli_live_test_pattern PROPERTIES TIMEOUT 120)
  endif()

  # oi_cli bench：重复精度与耗时统计。
  set(oi_cli_bench_cn_dir "${CMAKE_CURRENT_BINARY_DIR}/基准测试目录")
  configure_file(${oi_cli_data}/bright6.pgm "${oi_cli_bench_cn_dir}/样本1.pgm" COPYONLY)
  configure_file(${oi_cli_data}/bright6.pgm "${oi_cli_bench_cn_dir}/样本2.pgm" COPYONLY)
  file(WRITE "${oi_cli_bench_cn_dir}/说明.txt" "not an image\n")
  set(oi_cli_bench_empty_dir "${CMAKE_CURRENT_BINARY_DIR}/bench_empty_dir")
  file(MAKE_DIRECTORY "${oi_cli_bench_empty_dir}")
  file(WRITE "${oi_cli_bench_empty_dir}/readme.txt" "no images here\n")

  function(oi_add_cli_bench_test name flow inputs expect_rc)
    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND}
      "-DOI_CLI=$<TARGET_FILE:oi_cli>"
      "-DFLOW=${flow}"
      "-DINPUTS=${inputs}"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_example_threshold>"
      "-DEXPECT_RC=${expect_rc}"
      ${ARGN}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cli/check_cli_bench.cmake)
  endfunction()

  oi_add_cli_bench_test(oi_cli_bench_count_bright ${oi_cli_data}/count_bright.json
    ${oi_cli_data}/bright6.pgm 0
    "-DEXTRA_ARGS=--repeat|3"
    "-DEXPECT_STDOUT=bright_pixels .px.: n=3/3 mean=6\\.0000 std=0\\.0000.*pass=3 fail=0 unknown=0.*timing .ms, 3 run.s..:.*total:")
  oi_add_cli_bench_test(oi_cli_bench_chinese_dir "${oi_cli_cn_dir}/亮点计数.json"
    "${oi_cli_bench_cn_dir}" 0
    "-DEXPECT_STDOUT=images: 2 file.s., repeat 1, warmup 1, 2 run.s..*bright_pixels .px.: n=2/2 mean=6\\.0000 std=0\\.0000")
  oi_add_cli_bench_test(oi_cli_bench_fail_verdict ${oi_cli_data}/count_bright_strict.json
    ${oi_cli_data}/bright6.pgm 0
    "-DEXPECT_STDOUT=bright_pixels .px.: n=1/1 mean=6\\.0000 std=- .*pass=0 fail=1 unknown=0")
  oi_add_cli_bench_test(oi_cli_bench_missing_image ${oi_cli_data}/count_bright.json
    ${oi_cli_data}/no_such_image.pgm 1
    "-DEXPECT_STDERR=error: .*no_such_image\\.pgm:")
  oi_add_cli_bench_test(oi_cli_bench_bad_repeat ${oi_cli_data}/count_bright.json
    ${oi_cli_data}/bright6.pgm 1
    "-DEXTRA_ARGS=--repeat|0"
    "-DEXPECT_STDERR=--repeat must be an integer")
  oi_add_cli_bench_test(oi_cli_bench_empty_dir ${oi_cli_data}/count_bright.json
    "${oi_cli_bench_empty_dir}" 1
    "-DEXPECT_STDERR=no supported image")
  oi_add_cli_bench_test(oi_cli_bench_too_many_runs ${oi_cli_data}/count_bright.json
    "${oi_cli_data}/bright6.pgm|${oi_cli_data}/bright6.pgm" 1
    "-DEXTRA_ARGS=--repeat|600000"
    "-DEXPECT_STDERR=too many runs: 2 image\\(s\\) x repeat 600000 = 1200000, must not exceed 1000000")

  set(oi_cli_bench_csv "${CMAKE_CURRENT_BINARY_DIR}/基准测试_明细.csv")
  # 1 个测量字段 + 2 个耗时行（count、total）= 3 行/次 × 3 次 + 1 行表头 = 10 行。
  oi_add_cli_bench_test(oi_cli_bench_csv ${oi_cli_data}/count_bright.json
    ${oi_cli_data}/bright6.pgm 0
    "-DEXTRA_ARGS=--repeat|3|--csv|${oi_cli_bench_csv}"
    "-DCHECK_CSV_PATH=${oi_cli_bench_csv}"
    "-DEXPECT_CSV_HEADER=run,image,output,index,field,unit,value"
    "-DEXPECT_CSV_LINES=10"
    "-DEXPECT_CSV_ROW_REGEX=^1,.*(/|\\\\)bright6\\.pgm,count\\.measurements,,bright_pixels,px,6$")

  if(TARGET oi_plugin_measure_caliper)
    oi_add_cli_bench_test(oi_cli_bench_caliper_shift ${oi_cli_data}/caliper_direct_mm.json
      "${oi_cli_data}/step64.pgm|${oi_cli_data}/step64_shift.pgm" 0
      "-DEXPECT_STDOUT=caliper\\.edges\\[0\\]:.*x_px \\(px\\): n=2/2 mean=(30\\.999[0-9]|31\\.000[0-9]) std=0\\.707[0-2] min=(30\\.499[0-9]|30\\.500[0-9]) max=(31\\.499[0-9]|31\\.500[0-9]) range=(0\\.999[0-9]|1\\.000[0-9])")

    set(oi_cli_bench_caliper_csv "${CMAKE_CURRENT_BINARY_DIR}/bench_caliper.csv")
    # 1 个测量字段（edge_x）+ 6 个边缘位姿字段（含毫米坐标）+ 2 个耗时行（caliper、total）= 9 行/次 × 2 次 + 1 行表头 = 19 行。
    oi_add_cli_bench_test(oi_cli_bench_caliper_csv ${oi_cli_data}/caliper_direct_mm.json
      "${oi_cli_data}/step64.pgm|${oi_cli_data}/step64_shift.pgm" 0
      "-DEXTRA_ARGS=--csv|${oi_cli_bench_caliper_csv}"
      "-DCHECK_CSV_PATH=${oi_cli_bench_caliper_csv}"
      "-DEXPECT_CSV_HEADER=run,image,output,index,field,unit,value"
      "-DEXPECT_CSV_LINES=19"
      "-DEXPECT_CSV_ROW_REGEX=^1,.*(/|\\\\)step64\\.pgm,caliper\\.edges,0,x_px,px,(30\\.5|30\\.4999[0-9]*|30\\.5000[0-9]*)$")
  endif()
endif()

if(TARGET oi_station_server)
  # 运行记录用的 SQLite：中文路径、WAL 和读写。
  add_executable(oi_station_sqlite_tests oi_station/test_sqlite.cpp)
  target_link_libraries(oi_station_sqlite_tests PRIVATE oi_station_server)
  add_test(NAME oi_station_sqlite_tests COMMAND oi_station_sqlite_tests)

  # Python 算子 C++ 这一头（任务 045）：用一个假的 Python，不用装 Python。
  add_executable(oi_fake_python python_host/fake_python.cpp)
  target_link_libraries(oi_fake_python PRIVATE oi_python_host)
  if(WIN32)
    # 命令行参数按 UTF-8 传进来，同 oi_station。
    target_sources(oi_fake_python PRIVATE ${PROJECT_SOURCE_DIR}/apps/oi_station/oi_station.manifest)
  endif()
  add_executable(oi_python_host_tests python_host/test_python_host.cpp)
  target_link_libraries(oi_python_host_tests PRIVATE oi_python_host)
  add_dependencies(oi_python_host_tests oi_fake_python)
  target_compile_definitions(oi_python_host_tests PRIVATE
    OI_FAKE_PYTHON_PATH="$<TARGET_FILE:oi_fake_python>")
  add_test(NAME oi_python_host_tests COMMAND oi_python_host_tests)
  set_tests_properties(oi_python_host_tests PROPERTIES TIMEOUT 120)

  # 用真的 Python（要有 numpy）再测一遍。没指定时用随产品带的（OI_WITH_PYTHON=ON），或者找得到的 python3；没有就不测。
  if(OI_WITH_PYTHON AND NOT DEFINED CACHE{OI_TEST_PYTHON})
    set(OI_TEST_PYTHON "${OI_PYTHON_EXECUTABLE}")
  elseif(NOT DEFINED CACHE{OI_TEST_PYTHON})
    find_program(oi_system_python NAMES python3 python)
    set(oi_test_python "")
    if(oi_system_python)
      execute_process(COMMAND ${oi_system_python} -I -c "import numpy, sys; assert sys.version_info >= (3, 10)"
        RESULT_VARIABLE oi_python_result OUTPUT_QUIET ERROR_QUIET)
      if(oi_python_result EQUAL 0)
        set(oi_test_python ${oi_system_python})
      endif()
    endif()
    set(OI_TEST_PYTHON "${oi_test_python}" CACHE FILEPATH
      "Python 3.10+ with numpy for the Python operator tests; empty skips them")
  endif()
  if(OI_TEST_PYTHON)
    add_executable(oi_python_scripts_tests python_host/test_python_scripts.cpp)
    target_link_libraries(oi_python_scripts_tests PRIVATE oi_python_host)
    add_dependencies(oi_python_scripts_tests oi_python_package)
    target_compile_definitions(oi_python_scripts_tests PRIVATE
      OI_TEST_PYTHON="${OI_TEST_PYTHON}"
      OI_TEST_PYTHON_HOME="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/python")
    add_test(NAME oi_python_scripts_tests COMMAND oi_python_scripts_tests)
    set_tests_properties(oi_python_scripts_tests PROPERTIES TIMEOUT 120)
  else()
    message(STATUS "OI_TEST_PYTHON is empty: Python operators are only tested with a fake Python")
  endif()

  # 起停子进程（训练程序）：用一个假的训练程序，不用装 Python。
  add_executable(oi_fake_child oi_station/fake_child.cpp)
  target_link_libraries(oi_fake_child PRIVATE oi_station_server)
  # 用 std::getenv 读回环境变量，MSVC 会报 C4996。
  target_compile_definitions(oi_fake_child PRIVATE _CRT_SECURE_NO_WARNINGS)
  if(WIN32)
    # 命令行参数按 UTF-8 传进来，同 oi_station。
    target_sources(oi_fake_child PRIVATE ${PROJECT_SOURCE_DIR}/apps/oi_station/oi_station.manifest)
  endif()
  add_executable(oi_station_child_tests oi_station/test_child_process.cpp)
  target_link_libraries(oi_station_child_tests PRIVATE oi_station_server)
  add_dependencies(oi_station_child_tests oi_fake_child)
  target_compile_definitions(oi_station_child_tests PRIVATE
    OI_FAKE_CHILD_PATH="$<TARGET_FILE:oi_fake_child>")
  add_test(NAME oi_station_child_tests COMMAND oi_station_child_tests)
  set_tests_properties(oi_station_child_tests PROPERTIES TIMEOUT 120)

  # 从 ZIP 里取文件、SHA-256（装显卡加速的运行库用）。
  add_executable(oi_station_zip_tests oi_station/test_zip_file.cpp)
  target_link_libraries(oi_station_zip_tests PRIVATE oi_station_server)
  add_test(NAME oi_station_zip_tests COMMAND oi_station_zip_tests)

  # oi_station 的账号：base64、Argon2id 密码哈希、账号文件、管账号的命令；再用真的程序跑一遍命令行。
  add_executable(oi_station_accounts_tests oi_station/test_accounts.cpp)
  target_link_libraries(oi_station_accounts_tests PRIVATE oi_station_server)
  add_test(NAME oi_station_accounts_tests COMMAND oi_station_accounts_tests)
  set_tests_properties(oi_station_accounts_tests PROPERTIES TIMEOUT 300)

  add_test(NAME oi_station_account_cli COMMAND ${CMAKE_COMMAND}
    "-DOI_STATION=$<TARGET_FILE:oi_station>"
    "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/oi_station_账号命令行"
    -P ${CMAKE_CURRENT_SOURCE_DIR}/oi_station/check_account_cli.cmake)
  set_tests_properties(oi_station_account_cli PROPERTIES TIMEOUT 300)

  # 登录：时间和令牌的写法、审计日志、令牌和登录失败次数限制（假时钟）。
  add_executable(oi_station_auth_tests oi_station/test_auth.cpp)
  target_link_libraries(oi_station_auth_tests PRIVATE oi_station_server)
  add_test(NAME oi_station_auth_tests COMMAND oi_station_auth_tests)
  set_tests_properties(oi_station_auth_tests PROPERTIES TIMEOUT 300)

  # 推给界面的数据：流程输出的 JSON、图像的二进制消息、预览图的缩小、原图局部的裁剪。
  add_executable(oi_station_messages_tests oi_station/test_messages.cpp)
  target_link_libraries(oi_station_messages_tests PRIVATE oi_station_server)
  add_test(NAME oi_station_messages_tests COMMAND oi_station_messages_tests)

  # 样图的解码：按文件头认格式、先算解码要多大内存，各种格式和位深（带 OpenCV 时用它编出测试图）。
  add_executable(oi_station_decode_tests oi_station/test_image_decode.cpp)
  target_link_libraries(oi_station_decode_tests PRIVATE oi_station_server)
  if(TARGET oi::cv_imgio)
    target_link_libraries(oi_station_decode_tests PRIVATE oi::cv_imgio)
    target_compile_definitions(oi_station_decode_tests PRIVATE OI_TEST_WITH_OPENCV=1)
  endif()
  add_test(NAME oi_station_decode_tests COMMAND oi_station_decode_tests)

  # 运行：开始、停止、状态、留着的帧，用假相机和示例插件的流程（直接调 RunManager，也起服务调接口）。
  if(TARGET oi_plugin_example_threshold)
    add_executable(oi_station_run_tests oi_station/test_run.cpp cli/fake_cameras.cpp)
    target_link_libraries(oi_station_run_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_run_tests oi_test_plugins)
    target_compile_definitions(oi_station_run_tests PRIVATE
      OI_TEST_PATTERN_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_pattern>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_run_tests COMMAND oi_station_run_tests)
    set_tests_properties(oi_station_run_tests PROPERTIES TIMEOUT 300)

    add_executable(oi_station_replay_tests oi_station/test_replay.cpp)
    target_link_libraries(oi_station_replay_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_replay_tests oi_test_plugins)
    target_compile_definitions(oi_station_replay_tests PRIVATE
      OI_TEST_PATTERN_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_pattern>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_replay_tests COMMAND oi_station_replay_tests)
    set_tests_properties(oi_station_replay_tests PROPERTIES TIMEOUT 300)

    # 工件编号（任务 029）：按时间对应、只用一次、接口、记录库的升级。
    add_executable(oi_station_part_ids_tests oi_station/test_part_ids.cpp)
    target_link_libraries(oi_station_part_ids_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_part_ids_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_part_ids_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_part_ids_tests COMMAND oi_station_part_ids_tests)
    set_tests_properties(oi_station_part_ids_tests PROPERTIES TIMEOUT 300)

    # 拍照信号（任务 034）：接口、WebSocket 消息、运行状态里的字段，用测试相机。
    add_executable(oi_station_trigger_tests oi_station/test_trigger.cpp)
    target_link_libraries(oi_station_trigger_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_trigger_tests oi_test_plugins)
    target_compile_definitions(oi_station_trigger_tests PRIVATE
      OI_TEST_PATTERN_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_pattern>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_trigger_tests COMMAND oi_station_trigger_tests)
    set_tests_properties(oi_station_trigger_tests PROPERTIES TIMEOUT 120)

    # 调曝光（任务 042）：接口、放开时改回原值、断开和没人管，用测试里的模拟相机。
    add_executable(oi_station_camera_tune_tests oi_station/test_camera_tune.cpp)
    target_link_libraries(oi_station_camera_tune_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_camera_tune_tests oi_test_plugins)
    target_compile_definitions(oi_station_camera_tune_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_camera_tune_tests COMMAND oi_station_camera_tune_tests)
    set_tests_properties(oi_station_camera_tune_tests PROPERTIES TIMEOUT 120)

    # 调曝光接真的 acquire.aravis：模拟的网口相机一个程序，模拟的 USB3 相机一个（它不能链接 Aravis，见
    # oi_acquire_aravis_usb_tests）。
    if(TARGET oi_plugin_acquire_aravis)
      add_executable(oi_station_tune_gige_tests oi_station/test_camera_tune_aravis.cpp)
      target_link_libraries(oi_station_tune_gige_tests PRIVATE oi_station_server oi::aravis)
      add_dependencies(oi_station_tune_gige_tests oi_plugin_acquire_aravis)
      target_compile_definitions(oi_station_tune_gige_tests PRIVATE
        OI_ACQUIRE_ARAVIS_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_acquire_aravis>")
      add_test(NAME oi_station_tune_gige_tests COMMAND oi_station_tune_gige_tests)
      # 两个测试都在 127.0.0.1 上开模拟的网口相机，端口是固定的，不能同时跑。
      set_tests_properties(oi_station_tune_gige_tests oi_acquire_aravis_tests PROPERTIES
        TIMEOUT 120 RESOURCE_LOCK oi_gige_simulator)
    endif()
    if(TARGET oi_fake_libusb)
      add_executable(oi_station_tune_usb_tests oi_station/test_camera_tune_aravis.cpp)
      target_include_directories(oi_station_tune_usb_tests PRIVATE plugins)
      target_link_libraries(oi_station_tune_usb_tests PRIVATE oi_station_server)
      add_dependencies(oi_station_tune_usb_tests oi_plugin_acquire_aravis oi_fake_libusb)
      target_compile_definitions(oi_station_tune_usb_tests PRIVATE
        OI_FAKE_LIBUSB_PATH="$<TARGET_FILE:oi_fake_libusb>"
        OI_ACQUIRE_ARAVIS_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_acquire_aravis>")
      add_test(NAME oi_station_tune_usb_tests COMMAND oi_station_tune_usb_tests)
      set_tests_properties(oi_station_tune_usb_tests PROPERTIES TIMEOUT 120)
    endif()

    # 从 PLC 收拍照信号（任务 034）：设置、寄存器和时序、断线重连，用模拟 PLC。
    add_executable(oi_station_plc_link_tests oi_station/test_plc_link.cpp)
    target_link_libraries(oi_station_plc_link_tests PRIVATE oi_station_server)
    target_include_directories(oi_station_plc_link_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_dependencies(oi_station_plc_link_tests oi_test_plugins)
    target_compile_definitions(oi_station_plc_link_tests PRIVATE
      OI_TEST_PATTERN_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_pattern>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    if(MSVC)
      # 用 std::getenv 读触发多少件，MSVC 会报 C4996。
      target_compile_definitions(oi_station_plc_link_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME oi_station_plc_link_tests COMMAND oi_station_plc_link_tests)
    set_tests_properties(oi_station_plc_link_tests PROPERTIES TIMEOUT 300)

    # 推给 MES（任务 029）：配置文件、断线补发、各种应答，用假的 MES。
    add_executable(oi_station_mes_tests oi_station/test_mes.cpp)
    target_link_libraries(oi_station_mes_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_mes_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_mes_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_mes_tests COMMAND oi_station_mes_tests)
    set_tests_properties(oi_station_mes_tests PROPERTIES TIMEOUT 300)

    # 对接设置（任务 031）：读、存设置的接口，文件权限，运行中换 MES。
    add_executable(oi_station_integration_tests oi_station/test_integration.cpp)
    target_link_libraries(oi_station_integration_tests PRIVATE oi_station_server)
    if(WIN32)
      target_link_libraries(oi_station_integration_tests PRIVATE advapi32)
    endif()
    add_dependencies(oi_station_integration_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_integration_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_integration_tests COMMAND oi_station_integration_tests)
    set_tests_properties(oi_station_integration_tests PROPERTIES TIMEOUT 300)

    # 从接口管账号（任务 035）：权限，改了马上生效，和命令行交替改。
    add_executable(oi_station_users_tests oi_station/test_users.cpp)
    target_link_libraries(oi_station_users_tests PRIVATE oi_station_server)
    if(WIN32)
      target_link_libraries(oi_station_users_tests PRIVATE advapi32)
    endif()
    add_dependencies(oi_station_users_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_users_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_users_tests COMMAND oi_station_users_tests)
    set_tests_properties(oi_station_users_tests PROPERTIES TIMEOUT 300)

    # 网页和接口的加密（任务 039）：证书的生成和导入，加密的端口，别的电脑只能用加密连接。不带 OpenSSL
    # 编译时只查接口写明这个版本不带加密。
    add_executable(oi_station_https_tests oi_station/test_https.cpp)
    target_link_libraries(oi_station_https_tests PRIVATE oi_station_server)
    if(WIN32)
      target_link_libraries(oi_station_https_tests PRIVATE advapi32)
    endif()
    add_dependencies(oi_station_https_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_https_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_https_tests COMMAND oi_station_https_tests)
    set_tests_properties(oi_station_https_tests PROPERTIES TIMEOUT 300)

    if(TARGET oi::openssl)
      # 对接的加密（任务 039）：发给 https 的 MES、检查它的证书，加密的 OPC UA 客户端和信任名单。
      add_executable(oi_station_encryption_tests oi_station/test_encryption.cpp)
      target_link_libraries(oi_station_encryption_tests PRIVATE oi_station_server oi_open62541)
      if(WIN32)
        target_link_libraries(oi_station_encryption_tests PRIVATE advapi32)
      endif()
      add_dependencies(oi_station_encryption_tests oi_plugin_example_threshold)
      target_compile_definitions(oi_station_encryption_tests PRIVATE
        OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
        OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
      add_test(NAME oi_station_encryption_tests COMMAND oi_station_encryption_tests)
      set_tests_properties(oi_station_encryption_tests PROPERTIES TIMEOUT 300)
    endif()

    # OPC UA 服务器（任务 029）：用 open62541 自带的客户端。
    add_executable(oi_station_opcua_tests oi_station/test_opcua.cpp)
    target_link_libraries(oi_station_opcua_tests PRIVATE oi_station_server oi_open62541)
    add_dependencies(oi_station_opcua_tests oi_plugin_example_threshold oi_plugin_test_pattern)
    target_compile_definitions(oi_station_opcua_tests PRIVATE
      OI_TEST_PATTERN_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_test_pattern>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_opcua_tests COMMAND oi_station_opcua_tests)
    set_tests_properties(oi_station_opcua_tests PROPERTIES TIMEOUT 300)

    # WebSocket 推送：订阅、发送队列、推送中心（假的连接），再起服务用 WebSocket 客户端连。
    add_executable(oi_station_events_tests oi_station/test_events.cpp)
    target_link_libraries(oi_station_events_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_events_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_events_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_events_tests COMMAND oi_station_events_tests)
    set_tests_properties(oi_station_events_tests PROPERTIES TIMEOUT 300)

    # 锁、读工位文件和流程：LockManager（假时钟），再起服务调接口、用 WebSocket 收锁的变化。
    add_executable(oi_station_locks_tests oi_station/test_locks.cpp)
    target_link_libraries(oi_station_locks_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_locks_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_locks_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_locks_tests COMMAND oi_station_locks_tests)
    set_tests_properties(oi_station_locks_tests PROPERTIES TIMEOUT 300)

    # 替换工位文件和流程：检查的顺序、写出来的原文、备份、审计日志、config_changed（假时钟）。
    add_executable(oi_station_replace_tests oi_station/test_replace.cpp)
    target_link_libraries(oi_station_replace_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_replace_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_replace_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_replace_tests COMMAND oi_station_replace_tests)
    set_tests_properties(oi_station_replace_tests PROPERTIES TIMEOUT 300)

    # 运行中改参数（接口文档 3.30）：检查顺序、多工位共用、回滚、文件外部改动、启停并发压测。
    add_executable(oi_station_flow_params_tests oi_station/test_flow_params.cpp)
    target_link_libraries(oi_station_flow_params_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_flow_params_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_flow_params_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_flow_params_tests COMMAND oi_station_flow_params_tests)
    set_tests_properties(oi_station_flow_params_tests PROPERTIES TIMEOUT 300)

    # 试跑流程（接口文档 3.11）：读正文、去掉有副作用的节点、返回的 JSON（纯函数），再起服务调接口
    # （测试算子）。
    add_executable(oi_station_try_tests oi_station/test_try.cpp)
    target_link_libraries(oi_station_try_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_try_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_try_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_try_tests COMMAND oi_station_try_tests)
    set_tests_properties(oi_station_try_tests PROPERTIES TIMEOUT 300)

    # 样图（接口文档 3.12）：内存里的样图（纯类），再起服务调接口：上传、列出、取图、删除、正文的上限。
    add_executable(oi_station_samples_tests oi_station/test_samples.cpp)
    target_link_libraries(oi_station_samples_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_samples_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_samples_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    if(TARGET oi::cv_imgio)
      target_link_libraries(oi_station_samples_tests PRIVATE oi::cv_imgio)
      target_compile_definitions(oi_station_samples_tests PRIVATE OI_TEST_WITH_OPENCV=1)
    endif()
    add_test(NAME oi_station_samples_tests COMMAND oi_station_samples_tests)
    set_tests_properties(oi_station_samples_tests PROPERTIES TIMEOUT 300)

    # 名字的规则和上传大文件（接口文档 3.17）：纯类，再起服务调接口。
    add_executable(oi_station_uploads_tests oi_station/test_uploads.cpp)
    target_link_libraries(oi_station_uploads_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_uploads_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_uploads_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_uploads_tests COMMAND oi_station_uploads_tests)
    set_tests_properties(oi_station_uploads_tests PROPERTIES TIMEOUT 300)

    # 模型库（接口文档 3.18）：ModelLibrary，再起服务调接口。
    add_executable(oi_station_models_tests oi_station/test_models.cpp)
    target_link_libraries(oi_station_models_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_models_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_models_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_models_tests COMMAND oi_station_models_tests)
    set_tests_properties(oi_station_models_tests PROPERTIES TIMEOUT 300)

    # 字模库（接口文档 3.28）：FontLibrary，再起服务调接口。
    add_executable(oi_station_fonts_tests oi_station/test_fonts.cpp)
    target_link_libraries(oi_station_fonts_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_fonts_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_fonts_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_fonts_tests COMMAND oi_station_fonts_tests)
    set_tests_properties(oi_station_fonts_tests PROPERTIES TIMEOUT 300)

    # Python 算子（接口文档 3.32）：存、删、运行中换脚本，用假的 Python。
    add_executable(oi_station_python_tests oi_station/test_python.cpp)
    target_link_libraries(oi_station_python_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_python_tests oi_plugin_example_threshold oi_fake_python)
    target_compile_definitions(oi_station_python_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_FAKE_PYTHON_PATH="$<TARGET_FILE:oi_fake_python>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_python_tests COMMAND oi_station_python_tests)
    set_tests_properties(oi_station_python_tests PROPERTIES TIMEOUT 300)

    # 显卡加速（接口文档 3.25）：装运行库、打开、关掉，运行时用哪个推理后端。用假的显卡和插件。
    add_executable(oi_station_acceleration_tests oi_station/test_acceleration.cpp)
    target_link_libraries(oi_station_acceleration_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_acceleration_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_acceleration_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_acceleration_tests COMMAND oi_station_acceleration_tests)
    set_tests_properties(oi_station_acceleration_tests PROPERTIES TIMEOUT 300)

    # 显卡检查（接口文档 3.25）：比较结果的规则，再起服务用假的显卡调接口。
    add_executable(oi_station_acceleration_check_tests oi_station/test_acceleration_check.cpp)
    target_link_libraries(oi_station_acceleration_check_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_acceleration_check_tests oi_plugin_example_threshold oi_fake_child)
    target_compile_definitions(oi_station_acceleration_check_tests PRIVATE
      OI_FAKE_CHILD_PATH="$<TARGET_FILE:oi_fake_child>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_acceleration_check_tests COMMAND oi_station_acceleration_check_tests)
    set_tests_properties(oi_station_acceleration_check_tests PROPERTIES TIMEOUT 300)

    # 训练环境的状态和数据集（接口文档 3.19、3.20）：路径规则、DatasetStore，再起服务调接口。
    add_executable(oi_station_datasets_tests oi_station/test_datasets.cpp)
    target_link_libraries(oi_station_datasets_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_datasets_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_datasets_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_datasets_tests COMMAND oi_station_datasets_tests)
    set_tests_properties(oi_station_datasets_tests PROPERTIES TIMEOUT 300)

    # 一个数据集的标注（接口文档 3.23）：COCO 的读写，检查界面发来的目标和类别。
    add_executable(oi_station_label_document_tests oi_station/test_label_document.cpp)
    target_link_libraries(oi_station_label_document_tests PRIVATE oi_station_server)
    target_compile_definitions(oi_station_label_document_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_label_document_tests COMMAND oi_station_label_document_tests)

    # 在界面里标注（接口文档 3.23）：标注怎么存，再起服务调接口。
    add_executable(oi_station_labels_tests oi_station/test_labels.cpp)
    target_link_libraries(oi_station_labels_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_labels_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_labels_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_labels_tests COMMAND oi_station_labels_tests)
    set_tests_properties(oi_station_labels_tests PROPERTIES TIMEOUT 300)

    # 训练任务（接口文档 3.22）怎么跑、怎么存：JobRunner，用假的训练程序。
    add_executable(oi_station_jobs_tests oi_station/test_training_jobs.cpp)
    target_link_libraries(oi_station_jobs_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_jobs_tests oi_fake_child)
    target_compile_definitions(oi_station_jobs_tests PRIVATE
      OI_FAKE_CHILD_PATH="$<TARGET_FILE:oi_fake_child>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_jobs_tests COMMAND oi_station_jobs_tests)
    set_tests_properties(oi_station_jobs_tests PROPERTIES TIMEOUT 120)

    # 标注助手（接口文档 3.24）的起停、排队、超时：AnnotationAssistant，用假的助手程序。
    add_executable(oi_station_assistant_tests oi_station/test_annotation_assistant.cpp)
    target_link_libraries(oi_station_assistant_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_assistant_tests oi_fake_child)
    target_compile_definitions(oi_station_assistant_tests PRIVATE
      OI_FAKE_CHILD_PATH="$<TARGET_FILE:oi_fake_child>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_assistant_tests COMMAND oi_station_assistant_tests)
    set_tests_properties(oi_station_assistant_tests PROPERTIES TIMEOUT 120)

    # 权重清单和开始训练任务的请求（接口文档 3.21、3.22）。
    add_executable(oi_station_training_requests_tests oi_station/test_training_requests.cpp)
    target_link_libraries(oi_station_training_requests_tests PRIVATE oi_station_server)
    target_compile_definitions(oi_station_training_requests_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_training_requests_tests COMMAND oi_station_training_requests_tests)

    # 权重和训练任务的接口（接口文档 3.21、3.22）：起服务调接口，用假的训练程序。
    add_executable(oi_station_training_tests oi_station/test_training_api.cpp)
    target_link_libraries(oi_station_training_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_training_tests oi_fake_child oi_plugin_example_threshold)
    target_compile_definitions(oi_station_training_tests PRIVATE
      OI_FAKE_CHILD_PATH="$<TARGET_FILE:oi_fake_child>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_training_tests COMMAND oi_station_training_tests)
    set_tests_properties(oi_station_training_tests PROPERTIES TIMEOUT 300)

    # 装训练环境（接口文档 3.19）：显卡、代理、目录的检查，再从接口装一遍，uv 和训练程序用假的。
    add_executable(oi_station_training_setup_tests oi_station/test_training_setup.cpp)
    target_link_libraries(oi_station_training_setup_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_training_setup_tests oi_fake_child oi_plugin_example_threshold)
    target_compile_definitions(oi_station_training_setup_tests PRIVATE
      OI_FAKE_CHILD_PATH="$<TARGET_FILE:oi_fake_child>"
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_training_setup_tests COMMAND oi_station_training_setup_tests)
    set_tests_properties(oi_station_training_setup_tests PROPERTIES TIMEOUT 300)

    # 界面的静态文件和 --check 的自检请求：路径检查的纯函数，再起服务用客户端请求。
    add_executable(oi_station_ui_tests oi_station/test_ui_files.cpp)
    target_link_libraries(oi_station_ui_tests PRIVATE oi_station_server)
    add_dependencies(oi_station_ui_tests oi_plugin_example_threshold)
    target_compile_definitions(oi_station_ui_tests PRIVATE
      OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>"
      OI_CLI_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/cli")
    add_test(NAME oi_station_ui_tests COMMAND oi_station_ui_tests)
    set_tests_properties(oi_station_ui_tests PROPERTIES TIMEOUT 300)

    # 日志文件（--log-file）：时间戳、中文路径、多线程写入、10 MiB 轮转与最多 10 个文件上限。
    add_executable(oi_station_log_tests oi_station/test_log_file.cpp)
    target_link_libraries(oi_station_log_tests PRIVATE oi_station_server)
    add_test(NAME oi_station_log_tests COMMAND oi_station_log_tests)
    set_tests_properties(oi_station_log_tests PROPERTIES TIMEOUT 120)

    # Windows 服务命令行参数转义与服务名校验（三平台都跑）。
    add_executable(oi_station_service_args_tests oi_station/test_service_args.cpp)
    target_link_libraries(oi_station_service_args_tests PRIVATE oi_station_server)
    add_test(NAME oi_station_service_args_tests COMMAND oi_station_service_args_tests)
    set_tests_properties(oi_station_service_args_tests PROPERTIES TIMEOUT 60)

    # Windows 服务集成测试：仅 Windows 编译，无管理员权限时以退出码 77 跳过。
    if(WIN32)
      add_executable(oi_station_windows_service_tests oi_station/test_windows_service.cpp)
      target_link_libraries(oi_station_windows_service_tests PRIVATE oi_station_server advapi32)
      add_dependencies(oi_station_windows_service_tests oi_station oi_plugin_example_threshold)
      target_compile_definitions(oi_station_windows_service_tests PRIVATE
        OI_STATION_EXE_PATH="$<TARGET_FILE:oi_station>"
        OI_TEST_PLUGINS_DIR="$<TARGET_FILE_DIR:oi_plugin_example_threshold>")
      if(OI_TEST_PYTHON)
        add_dependencies(oi_station_windows_service_tests oi_python_package)
        target_compile_definitions(oi_station_windows_service_tests PRIVATE
          OI_TEST_PYTHON="${OI_TEST_PYTHON}")
      endif()
      add_test(NAME oi_station_windows_service_tests COMMAND oi_station_windows_service_tests)
      set_tests_properties(oi_station_windows_service_tests PROPERTIES
        SKIP_RETURN_CODE 77
        TIMEOUT 180)
    endif()

    # 起真的 oi_station 程序：用测试插件启动，--check 请求一次服务信息就退出，检查退出码和输出。
    add_test(NAME oi_station_check COMMAND ${CMAKE_COMMAND}
      "-DOI_STATION=$<TARGET_FILE:oi_station>"
      "-DPLUGINS=$<TARGET_FILE_DIR:oi_plugin_example_threshold>"
      "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/oi_station_启动检查"
      -P ${CMAKE_CURRENT_SOURCE_DIR}/oi_station/check_service_cli.cmake)
    set_tests_properties(oi_station_check PROPERTIES TIMEOUT 300)
  endif()
endif()

# oi_station：请求检查的纯函数，以及在进程内起服务、用 cpp-httplib 的客户端调接口。
if(TARGET oi_station_server AND TARGET oi_plugin_example_threshold)
  add_executable(oi_station_server_tests oi_station/test_station_server.cpp)
  target_link_libraries(oi_station_server_tests PRIVATE oi_station_server)
  add_dependencies(oi_station_server_tests oi_plugin_example_threshold)
  target_compile_definitions(oi_station_server_tests PRIVATE
    OI_TEST_PLUGIN_PATH="$<TARGET_FILE:oi_plugin_example_threshold>")
  add_test(NAME oi_station_server_tests COMMAND oi_station_server_tests)
  set_tests_properties(oi_station_server_tests PROPERTIES TIMEOUT 120)
endif()

# cmake --install 装出来的目录（cmake/OiInstall.cmake，任务 025）：文件都在、测试的东西没装进去，装好的 oi_cli 能加载
# 装好的全部插件，推理后端能加载装好的运行库，装好的 oi_station 能启动。
get_property(oi_installed_plugins GLOBAL PROPERTY OI_PLUGIN_TARGETS)
set(oi_install_plugin_files)
foreach(target IN LISTS oi_installed_plugins)
  list(APPEND oi_install_plugin_files "$<TARGET_FILE_NAME:${target}>")
endforeach()
set(oi_install_ort_files)
foreach(file IN LISTS OI_ONNXRUNTIME_RUNTIME_FILES)
  get_filename_component(name "${file}" NAME)
  list(APPEND oi_install_ort_files "${name}")
endforeach()
set(oi_install_ov_files)
foreach(file IN LISTS OI_OPENVINO_RUNTIME_FILES)
  get_filename_component(name "${file}" NAME)
  list(APPEND oi_install_ov_files "${name}")
endforeach()
# OpenSSL 的动态库，没打开 OI_WITH_OPENSSL 时为空。
set(oi_install_ssl_files)
foreach(file IN LISTS OI_OPENSSL_RUNTIME_FILES)
  get_filename_component(name "${file}" NAME)
  list(APPEND oi_install_ssl_files "${name}")
endforeach()
# 文字识别的模型，没打开 OI_WITH_OCR_MODELS 时为空。
set(oi_install_ocr_files ${OI_OCR_MODEL_FILES})
set(oi_install_not_installed lib bin/test_plugins "bin/oi_core_tests${CMAKE_EXECUTABLE_SUFFIX}")
# Python 的运行环境只有 Windows 上装；装了就用装好的 oi_cli 跑一个 Python 算子。
set(oi_install_python_flow)
if(WIN32 AND OI_WITH_PYTHON)
  set(oi_install_python_flow "${CMAKE_CURRENT_BINARY_DIR}/命令行测试/脚本/flow.json")
else()
  list(APPEND oi_install_not_installed bin/python/runtime)
endif()
# 用 vcpkg 编时，带进去的 vcpkg 包的许可证也要在（cmake/OiInstall.cmake 按 dependencies.json 挑）。
set(oi_install_vcpkg_licenses)
if(DEFINED VCPKG_INSTALLED_DIR AND OI_WITH_OPENCV)
  list(APPEND oi_install_vcpkg_licenses opencv4 zlib)
endif()
if(DEFINED VCPKG_INSTALLED_DIR AND OI_WITH_ARAVIS)
  list(APPEND oi_install_vcpkg_licenses aravis glib)
endif()
# add_test 的参数按分号拆开，列表改用 | 分隔，check_install.cmake 再换回来。
foreach(var oi_install_plugin_files oi_install_ort_files oi_install_ov_files oi_install_ssl_files
            oi_install_ocr_files oi_install_not_installed oi_install_vcpkg_licenses)
  string(REPLACE ";" "|" ${var} "${${var}}")
endforeach()
add_test(NAME oi_install_tree COMMAND ${CMAKE_COMMAND}
  "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
  "-DPREFIX=${CMAKE_CURRENT_BINARY_DIR}/install_tree"
  "-DCONFIG=$<CONFIG>"
  "-DEXE_SUFFIX=${CMAKE_EXECUTABLE_SUFFIX}"
  "-DCORE_FILE=$<TARGET_FILE_NAME:oi_core>"
  "-DAPPS=${OI_BUILD_APPS}"
  "-DPLUGINS=${oi_install_plugin_files}"
  "-DORT_FILES=${oi_install_ort_files}"
  "-DOV_FILES=${oi_install_ov_files}"
  "-DSSL_FILES=${oi_install_ssl_files}"
  "-DOCR_FILES=${oi_install_ocr_files}"
  "-DNOT_INSTALLED=${oi_install_not_installed}"
  "-DVCPKG_LICENSES=${oi_install_vcpkg_licenses}"
  "-DPYTHON_FLOW=${oi_install_python_flow}"
  "-DPYTHON_IMAGE=${CMAKE_CURRENT_SOURCE_DIR}/data/cli/bright6.pgm"
  -P ${CMAKE_CURRENT_SOURCE_DIR}/install/check_install.cmake)
set_tests_properties(oi_install_tree PROPERTIES TIMEOUT 600)

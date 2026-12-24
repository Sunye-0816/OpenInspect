# 不用 NVIDIA 开发包的部分：参数检查、数据转换、存编译结果，还有显卡驱动自带的接口（运行时加载）。总是编译，用假的显卡接口、
# 假的驱动测试（tests/plugins/test_infer_tensorrt.cpp、test_cuda_driver.cpp）。
add_library(oi_infer_tensorrt_impl STATIC cuda_driver.cpp engine_cache.cpp tensorrt_backend.cpp)
target_include_directories(oi_infer_tensorrt_impl PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../common/include)
target_link_libraries(oi_infer_tensorrt_impl PUBLIC oi::core)
set_target_properties(oi_infer_tensorrt_impl PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
if(MSVC)
  # cuda_driver.cpp 用 std::getenv 找系统目录，MSVC 会报 C4996。
  target_compile_definitions(oi_infer_tensorrt_impl PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# 真正调用 TensorRT 的部分和插件，要用 NVIDIA 开发包里的头文件，只在 OI_WITH_TENSORRT=ON 时编译。
if(OI_WITH_TENSORRT)
  add_library(oi_infer_tensorrt_runtime STATIC trt_runtime.cpp)
  target_link_libraries(oi_infer_tensorrt_runtime
    PUBLIC oi_infer_tensorrt_impl PRIVATE oi::tensorrt_headers)
  # NVIDIA 的头文件要包含 cuda_runtime_api.h，用我们自己写的那个（只有两个类型），不用装 CUDA。
  target_include_directories(oi_infer_tensorrt_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cuda_types)
  set_target_properties(oi_infer_tensorrt_runtime PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  oi_add_plugin(infer_tensorrt
    COMPONENT tensorrt
    SOURCES plugin_entry.cpp
    LIBS oi_infer_tensorrt_runtime)
endif()

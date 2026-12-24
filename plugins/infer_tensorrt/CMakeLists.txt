# 不碰显卡的部分（参数检查、数据转换、存编译结果）不依赖 NVIDIA 的东西，总是编译，用假的显卡接口测试
# （tests/plugins/test_infer_tensorrt.cpp）。
add_library(oi_infer_tensorrt_impl STATIC engine_cache.cpp tensorrt_backend.cpp)
target_include_directories(oi_infer_tensorrt_impl PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../common/include)
target_link_libraries(oi_infer_tensorrt_impl PUBLIC oi::core)
set_target_properties(oi_infer_tensorrt_impl PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

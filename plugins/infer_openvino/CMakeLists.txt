add_library(oi_infer_openvino_impl STATIC openvino_backend.cpp)
target_include_directories(oi_infer_openvino_impl PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_infer_openvino_impl PUBLIC oi::core oi::openvino_headers)
set_target_properties(oi_infer_openvino_impl PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

oi_add_plugin(infer_openvino
  COMPONENT openvino
  SOURCES plugin_entry.cpp
  LIBS oi_infer_openvino_impl)
oi_copy_openvino_runtime(oi_plugin_infer_openvino)

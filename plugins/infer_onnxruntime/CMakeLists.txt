oi_add_plugin(infer_onnxruntime
  COMPONENT onnxruntime
  SOURCES onnxruntime_backend.cpp
  LIBS oi::onnxruntime_headers)
oi_copy_onnxruntime_runtime(oi_plugin_infer_onnxruntime)

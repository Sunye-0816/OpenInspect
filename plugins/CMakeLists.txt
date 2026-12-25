# 每个子目录是一个插件。新插件在这里添加。
# common 是插件共用的代码（不是插件）：不依赖 OpenCV 的部分总是编译，依赖 OpenCV 的部分在它里面另有判断。
add_subdirectory(common)
add_subdirectory(example_threshold)
add_subdirectory(calib_to_world)
add_subdirectory(io_modbus_tcp)
add_subdirectory(measure_geometry)
add_subdirectory(judge_detections)
add_subdirectory(judge_text)
add_subdirectory(infer_tensorrt)

# 依赖 OpenCV 的部分只在 OI_WITH_OPENCV=ON 时编译。
if(OI_WITH_OPENCV)
  add_subdirectory(locate_shape_match)
  add_subdirectory(measure_caliper)
  add_subdirectory(measure_fit)
  add_subdirectory(detect_rf_detr)
  add_subdirectory(anomaly_dinomaly)
  add_subdirectory(read_ocr)
  add_subdirectory(read_code)
  add_subdirectory(read_ocr_font)
endif()

# 依赖 ONNX Runtime 的部分只在 OI_WITH_ONNXRUNTIME=ON 时编译。
if(OI_WITH_ONNXRUNTIME)
  add_subdirectory(infer_onnxruntime)
endif()

# 依赖 OpenVINO 的部分只在 OI_WITH_OPENVINO=ON 时编译。
if(OI_WITH_OPENVINO)
  add_subdirectory(infer_openvino)
endif()

# 依赖 Aravis 与 OpenCV 的相机驱动插件只在两者都打开时编译。
if(OI_WITH_ARAVIS AND OI_WITH_OPENCV)
  add_subdirectory(acquire_aravis)
  add_subdirectory(acquire_gentl)
endif()

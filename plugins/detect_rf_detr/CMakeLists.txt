# RF-DETR 深度学习插件（detect.rf_detr 等）：依赖 oi::model_input 做预处理，
# 运行时从注册表获取推理后端。
oi_add_plugin(detect_rf_detr
  SOURCES
    rf_detr_common.cpp
    detect_rf_detr_op.cpp
    plugin.cpp
  LIBS
    oi::model_input)

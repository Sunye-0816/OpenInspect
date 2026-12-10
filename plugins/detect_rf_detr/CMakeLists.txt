# RF-DETR 目标检测插件（detect.rf_detr）：依赖 oi::model_input 做预处理，运行时从注册表获取推理后端。
oi_add_plugin(detect_rf_detr
  SOURCES
    detect_rf_detr_op.cpp
  LIBS
    oi::model_input)

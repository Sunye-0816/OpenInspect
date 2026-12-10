# Dinomaly 缺陷检测插件（anomaly.dinomaly）：复用 oi::model_input 做预处理，运行时从宿主注册表获取推理后端。
oi_add_plugin(anomaly_dinomaly
  SOURCES
    anomaly_dinomaly_op.cpp
  LIBS
    oi::model_input
    oi::cv_bridge
    opencv_imgproc)

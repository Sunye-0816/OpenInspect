# 标定换算插件（calib.to_world）：只依赖核心的 oi/calibration.h，不需要 OpenCV。
oi_add_plugin(calib_to_world SOURCES to_world_op.cpp)

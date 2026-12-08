# 亚像素卡尺测量与公差判定插件（measure.caliper 与 measure.caliper_fixtured）。
oi_add_plugin(measure_caliper
  SOURCES
    caliper_op.cpp
  LIBS
    oi::cv_bridge
    opencv_imgproc)

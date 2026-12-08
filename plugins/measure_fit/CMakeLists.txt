# 亚像素找线和找圆插件（measure.find_line / measure.find_line_fixtured 等）。
oi_add_plugin(measure_fit
  SOURCES
    find_line_op.cpp
    plugin.cpp
  LIBS
    oi::edge_core
    oi::geom_fit)

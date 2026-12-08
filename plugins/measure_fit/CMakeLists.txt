# 亚像素找线和找圆插件（measure.find_line / find_line_fixtured / find_circle / find_circle_fixtured）。
oi_add_plugin(measure_fit
  SOURCES
    find_line_op.cpp
    find_circle_op.cpp
    plugin.cpp
  LIBS
    oi::edge_core
    oi::geom_fit)

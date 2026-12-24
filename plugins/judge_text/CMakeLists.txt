# judge.text（任务 036）：按读到的内容判定，读码和读文字共用，只依赖核心。
# 规则单独编成静态库，测试直接链接它。
add_library(oi_text_rule STATIC text_rule.cpp)
target_include_directories(oi_text_rule PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_text_rule PUBLIC oi::core)
set_target_properties(oi_text_rule PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

oi_add_plugin(judge_text SOURCES judge_text_op.cpp LIBS oi_text_rule)
# oi/op_params.h
target_include_directories(oi_plugin_judge_text PRIVATE
  ${PROJECT_SOURCE_DIR}/plugins/common/include)

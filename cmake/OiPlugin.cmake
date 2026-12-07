# oi_add_plugin(<name> SOURCES <files...> [LIBS <targets...>])
# 编译名为 oi_plugin_<name> 的动态库，输出到 ${OI_PLUGIN_OUTPUT_DIR}。
function(oi_add_plugin name)
  cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
  set(target oi_plugin_${name})
  add_library(${target} MODULE ${ARG_SOURCES})
  target_link_libraries(${target} PRIVATE oi::core ${ARG_LIBS})
  # 各平台统一命名为 oi_plugin_<name>.dll / .dylib / .so
  # （CMake 在 macOS 上默认给 MODULE 库加 .so 后缀，加载器会找不到）。
  set_target_properties(${target} PROPERTIES
    PREFIX ""
    SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LIBRARY_OUTPUT_DIRECTORY ${OI_PLUGIN_OUTPUT_DIR}
    RUNTIME_OUTPUT_DIRECTORY ${OI_PLUGIN_OUTPUT_DIR})
  foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER ${cfg} CFG)
    set_target_properties(${target} PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY_${CFG} ${OI_PLUGIN_OUTPUT_DIR}
      RUNTIME_OUTPUT_DIRECTORY_${CFG} ${OI_PLUGIN_OUTPUT_DIR})
  endforeach()
  if(TARGET oi_plugins)
    add_dependencies(oi_plugins ${target})
  endif()
endfunction()

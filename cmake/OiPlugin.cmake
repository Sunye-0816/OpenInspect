# oi_add_plugin(<name> SOURCES <files...> [LIBS <targets...>] [COMPONENT <组件>])
# 编译名为 oi_plugin_<name> 的动态库，输出到 ${OI_PLUGIN_OUTPUT_DIR}。
# cmake --install 时装到 bin/plugins/，属于组件 COMPONENT（默认 core，见 cmake/OiInstall.cmake）。
function(oi_add_plugin name)
  cmake_parse_arguments(ARG "" "COMPONENT" "SOURCES;LIBS" ${ARGN})
  if(NOT ARG_COMPONENT)
    set(ARG_COMPONENT core)
  endif()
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
  if(NOT WIN32)
    # 装好以后在上一级目录（bin/）找 oi_core，在插件自己的目录找随插件带的库。
    set_target_properties(${target} PROPERTIES
      INSTALL_RPATH "${OI_RPATH_ORIGIN}/..;${OI_RPATH_ORIGIN}")
  endif()
  if(TARGET oi_plugins)
    add_dependencies(oi_plugins ${target})
  endif()
  oi_install_binary(${target} ${OI_INSTALL_PLUGIN_DIR} ${ARG_COMPONENT})
  # tests/install 检查装好的目录里每个插件都在。
  set_property(GLOBAL APPEND PROPERTY OI_PLUGIN_TARGETS ${target})
endfunction()

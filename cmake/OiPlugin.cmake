# oi_add_plugin(<name> SOURCES <files...> [LIBS <targets...>])
# Builds a shared library named oi_plugin_<name> into ${OI_PLUGIN_OUTPUT_DIR}.
function(oi_add_plugin name)
  cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
  set(target oi_plugin_${name})
  add_library(${target} MODULE ${ARG_SOURCES})
  target_link_libraries(${target} PRIVATE oi::core ${ARG_LIBS})
  # Same file name pattern on every platform: oi_plugin_<name>.dll / .dylib / .so
  # (CMake's default MODULE suffix on macOS is .so, which the loader would skip).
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

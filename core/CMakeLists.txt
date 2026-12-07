# oi_core is a shared library so that the host and every plugin share one copy of the registry.
add_library(oi_core SHARED
  src/image.cpp
  src/license_policy.cpp
  src/registry.cpp
  src/plugin_loader.cpp)
add_library(oi::core ALIAS oi_core)
target_include_directories(oi_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_features(oi_core PUBLIC cxx_std_17)
set_target_properties(oi_core PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
if(NOT WIN32)
  target_link_libraries(oi_core PRIVATE ${CMAKE_DL_LIBS})
endif()

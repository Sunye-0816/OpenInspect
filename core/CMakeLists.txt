# oi_core 编译成动态库，这样宿主程序和所有插件共用同一份注册表。
add_library(oi_core SHARED
  src/calibration.cpp
  src/flow.cpp
  src/image.cpp
  src/json.cpp
  src/license_policy.cpp
  src/model_meta.cpp
  src/net.cpp
  src/platform.cpp
  src/registry.cpp
  src/station.cpp
  src/plugin_loader.cpp)
add_library(oi::core ALIAS oi_core)
target_include_directories(oi_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_compile_features(oi_core PUBLIC cxx_std_17)
set_target_properties(oi_core PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
if(WIN32)
  # oi/net.h 的实现用 Winsock2。
  target_link_libraries(oi_core PRIVATE ws2_32)
else()
  target_link_libraries(oi_core PRIVATE ${CMAKE_DL_LIBS})
endif()

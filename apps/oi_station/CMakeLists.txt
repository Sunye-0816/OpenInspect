# 检测服务 oi_station（任务 022），接口见 docs/api/service-api.md。
# cpp-httplib 和 nlohmann/json 带源码放在 third_party/，按登记只给本程序和它的测试用
# （third_party/dependencies.json）。
find_package(Threads REQUIRED)

# 两个库都只有头文件。作为系统头文件目录导出：它们自己的警告不受本项目警告即错误的影响。
add_library(oi_station_third_party INTERFACE)
target_include_directories(oi_station_third_party SYSTEM INTERFACE
  ${PROJECT_SOURCE_DIR}/third_party/cpp-httplib
  ${PROJECT_SOURCE_DIR}/third_party/nlohmann_json)
target_link_libraries(oi_station_third_party INTERFACE Threads::Threads)
if(WIN32)
  # cpp-httplib 用 Winsock。
  target_link_libraries(oi_station_third_party INTERFACE ws2_32)
endif()

# 服务本身编成静态库，测试（tests/oi_station）在进程内起服务。
add_library(oi_station_server STATIC
  api_json.cpp
  http_rules.cpp
  station_server.cpp
  time_text.cpp)
target_include_directories(oi_station_server PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_station_server PUBLIC oi::core oi_station_third_party)
target_compile_definitions(oi_station_server PUBLIC OI_STATION_VERSION="${PROJECT_VERSION}")

add_executable(oi_station main.cpp)
target_link_libraries(oi_station PRIVATE oi_station_server)
if(WIN32)
  # 让命令行参数按 UTF-8 传进来（中文路径），同 oi_cli.manifest。
  target_sources(oi_station PRIVATE oi_station.manifest)
endif()

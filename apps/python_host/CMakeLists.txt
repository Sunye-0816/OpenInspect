# 跑 Python 算子的代码（任务 045），oi_cli 和 oi_station 共用：起停子进程、共享内存、把脚本登记成算子。
# 不链接 Python：每个算子一个单独的进程，见 docs/adr/0002-python-operators-in-separate-processes.md。
find_package(Threads REQUIRED)
add_library(oi_python_host STATIC
  child_process.cpp
  local_service.cpp
  packages.cpp
  python_library.cpp
  python_operator.cpp
  python_process.cpp
  shared_block.cpp
  value_json.cpp)
target_include_directories(oi_python_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(oi_python_host SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/nlohmann_json)
target_link_libraries(oi_python_host PUBLIC oi::core Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # glibc 2.34 以前 shm_open 在 librt 里。
  target_link_libraries(oi_python_host PUBLIC rt)
endif()

# 脚本 import 的 openinspect 包放到程序旁边的 python/openinspect/，装的时候也在这里。
file(GLOB oi_python_sources CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/python/openinspect/*.py)
set(oi_python_package_dir ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/python/openinspect)
set(oi_python_compile)
if(OI_WITH_PYTHON)
  # 装好以后跑脚本的账号写不了这个目录，先编译成 .pyc（同 cmake/OiPythonRuntime.cmake）。
  set(oi_python_compile COMMAND ${OI_PYTHON_EXECUTABLE} -I -m compileall -q
      --invalidation-mode checked-hash ${oi_python_package_dir})
endif()
add_custom_target(oi_python_package ALL
  COMMAND ${CMAKE_COMMAND} -E rm -rf ${oi_python_package_dir}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${oi_python_package_dir}
  COMMAND ${CMAKE_COMMAND} -E copy ${oi_python_sources} ${oi_python_package_dir}
  ${oi_python_compile}
  COMMENT "Copying the openinspect Python package"
  VERBATIM)
install(DIRECTORY ${oi_python_package_dir}
  DESTINATION ${OI_INSTALL_BIN_DIR}/python COMPONENT python)

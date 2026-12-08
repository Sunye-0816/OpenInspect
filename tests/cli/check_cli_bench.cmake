# 运行一次 oi_cli bench，检查退出码和输出。由 tests/CMakeLists.txt 用 cmake -P 调用，参数用 -D 传入：
#   OI_CLI         oi_cli 可执行文件
#   FLOW           流程文件
#   INPUTS         图片或目录路径，多个用 | 分隔（避免 CMake 列表在 add_test 里展开）
#   PLUGINS        插件目录
#   EXPECT_RC      期望的退出码
#   EXTRA_ARGS     可选：附加命令行参数，多个用 | 分隔，如 "--repeat|3"
#   EXPECT_STDOUT  可选：标准输出必须匹配的正则
#   EXPECT_STDERR  可选：标准错误必须匹配的正则
foreach(var OI_CLI FLOW INPUTS PLUGINS EXPECT_RC)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "check_cli_bench.cmake: ${var} is not set")
  endif()
endforeach()

string(REPLACE "|" ";" input_list "${INPUTS}")
set(cmd "${OI_CLI}" bench "${FLOW}" ${input_list} --plugins "${PLUGINS}")
if(DEFINED EXTRA_ARGS)
  string(REPLACE "|" ";" extra_list "${EXTRA_ARGS}")
  list(APPEND cmd ${extra_list})
endif()

execute_process(
  COMMAND ${cmd}
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
  ENCODING UTF-8)

message(STATUS "exit code: ${rc}\n--- stdout ---\n${out}--- stderr ---\n${err}")
if(NOT rc STREQUAL EXPECT_RC)
  message(FATAL_ERROR "expected exit code ${EXPECT_RC}, got ${rc}")
endif()
if(DEFINED EXPECT_STDOUT AND NOT out MATCHES "${EXPECT_STDOUT}")
  message(FATAL_ERROR "stdout does not match: ${EXPECT_STDOUT}")
endif()
if(DEFINED EXPECT_STDERR AND NOT err MATCHES "${EXPECT_STDERR}")
  message(FATAL_ERROR "stderr does not match: ${EXPECT_STDERR}")
endif()

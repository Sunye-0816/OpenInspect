# 运行一次 oi_cli bench，检查退出码和输出。由 tests/CMakeLists.txt 用 cmake -P 调用，参数用 -D 传入：
#   OI_CLI         oi_cli 可执行文件
#   FLOW           流程文件
#   INPUTS         图片或目录路径，多个用 | 分隔（避免 CMake 列表在 add_test 里展开）
#   PLUGINS        插件目录
#   EXPECT_RC      期望的退出码
#   EXTRA_ARGS     可选：附加命令行参数，多个用 | 分隔，如 "--repeat|3"
#   EXPECT_STDOUT     可选：标准输出必须匹配的正则
#   EXPECT_STDERR     可选：标准错误必须匹配的正则
#   CHECK_CSV_PATH        可选：检查 --csv 输出文件（存在、UTF-8 BOM、表头、总行数、行内容）
#   EXPECT_CSV_HEADER     可选：去除 BOM 后的期望表头
#   EXPECT_CSV_LINES      可选：期望总行数（表头 + 字段数×R + 耗时行）
#   EXPECT_CSV_ROW_REGEX  可选：至少有一行 CSV 数据必须匹配的正则
foreach(var OI_CLI FLOW INPUTS PLUGINS EXPECT_RC)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "check_cli_bench.cmake: ${var} is not set")
  endif()
endforeach()

if(DEFINED CHECK_CSV_PATH AND EXISTS "${CHECK_CSV_PATH}")
  file(REMOVE "${CHECK_CSV_PATH}")
endif()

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

if(DEFINED CHECK_CSV_PATH)
  if(NOT EXISTS "${CHECK_CSV_PATH}")
    message(FATAL_ERROR "expected CSV file not found: ${CHECK_CSV_PATH}")
  endif()
  file(READ "${CHECK_CSV_PATH}" bom_hex LIMIT 3 HEX)
  if(NOT bom_hex STREQUAL "efbbbf")
    message(FATAL_ERROR "CSV file does not start with UTF-8 BOM (got ${bom_hex})")
  endif()
  file(READ "${CHECK_CSV_PATH}" csv_body OFFSET 3)
  string(REPLACE "\r\n" "\n" csv_body "${csv_body}")
  string(REGEX REPLACE "\n$" "" csv_trimmed "${csv_body}")
  if(csv_trimmed STREQUAL "")
    message(FATAL_ERROR "CSV file has no lines after BOM: ${CHECK_CSV_PATH}")
  endif()
  string(REPLACE ";" "__SEMI__" csv_safe "${csv_trimmed}")
  string(REPLACE "\n" ";" csv_lines "${csv_safe}")
  list(LENGTH csv_lines line_count)
  list(GET csv_lines 0 header_clean)
  if(DEFINED EXPECT_CSV_HEADER AND NOT header_clean STREQUAL "${EXPECT_CSV_HEADER}")
    message(FATAL_ERROR "CSV header mismatch: expected '${EXPECT_CSV_HEADER}', got '${header_clean}'")
  endif()
  if(DEFINED EXPECT_CSV_LINES AND NOT line_count EQUAL EXPECT_CSV_LINES)
    message(FATAL_ERROR "CSV line count mismatch: expected ${EXPECT_CSV_LINES}, got ${line_count}")
  endif()
  if(DEFINED EXPECT_CSV_ROW_REGEX)
    set(row_matched FALSE)
    foreach(line IN LISTS csv_lines)
      if(line MATCHES "${EXPECT_CSV_ROW_REGEX}")
        set(row_matched TRUE)
        break()
      endif()
    endforeach()
    if(NOT row_matched)
      message(FATAL_ERROR "no CSV row matches: ${EXPECT_CSV_ROW_REGEX}\n--- csv ---\n${csv_body}")
    endif()
  endif()
endif()

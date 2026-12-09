# 运行一次 oi_cli cameras 或 oi_cli grab，检查退出码、输出和抓图生成的 PNG 文件。
# 由 tests/CMakeLists.txt 用 cmake -P 调用，参数用 -D 传入：
#   OI_CLI                oi_cli 可执行文件
#   SUBCMD                子命令：cameras 或 grab
#   PLUGINS               插件目录
#   EXPECT_RC             期望的退出码
#   ARGS                  可选：传给子命令的参数，多个用 | 分隔
#   EXPECT_STDOUT         可选：标准输出必须匹配的正则
#   FORBID_STDOUT         可选：标准输出不得匹配的正则
#   EXPECT_STDERR         可选：标准错误必须匹配的正则
#   OUT_DIR               可选：grab 输出目录（运行前先清空）
#   EXPECT_PNG_COUNT      可选：期望在 OUT_DIR 中生成的 frame_*.png 文件个数
#   EXPECT_PNG_BIT_DEPTH  可选：期望每个 PNG 的 IHDR 位深（8 或 16）
foreach(var OI_CLI SUBCMD PLUGINS EXPECT_RC)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "check_cli_camera.cmake: ${var} is not set")
  endif()
endforeach()

if(DEFINED OUT_DIR AND EXISTS "${OUT_DIR}")
  file(REMOVE_RECURSE "${OUT_DIR}")
endif()

set(cmd "${OI_CLI}" "${SUBCMD}")
if(DEFINED ARGS)
  string(REPLACE "|" ";" arg_list "${ARGS}")
  list(APPEND cmd ${arg_list})
endif()
list(APPEND cmd "--plugins" "${PLUGINS}")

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
if(DEFINED FORBID_STDOUT AND out MATCHES "${FORBID_STDOUT}")
  message(FATAL_ERROR "stdout unexpectedly matches forbidden pattern: ${FORBID_STDOUT}")
endif()
if(DEFINED EXPECT_STDERR AND NOT err MATCHES "${EXPECT_STDERR}")
  message(FATAL_ERROR "stderr does not match: ${EXPECT_STDERR}")
endif()

if(DEFINED OUT_DIR AND DEFINED EXPECT_PNG_COUNT)
  file(GLOB png_files "${OUT_DIR}/frame_*.png")
  list(LENGTH png_files png_count)
  if(NOT png_count EQUAL EXPECT_PNG_COUNT)
    message(FATAL_ERROR
      "expected ${EXPECT_PNG_COUNT} frame_*.png file(s) in ${OUT_DIR}, found ${png_count}: ${png_files}")
  endif()
  foreach(png IN LISTS png_files)
    file(READ "${png}" magic_hex LIMIT 8 HEX)
    if(NOT magic_hex STREQUAL "89504e470d0a1a0a")
      message(FATAL_ERROR "file is not a valid PNG: ${png} (header ${magic_hex})")
    endif()
    if(DEFINED EXPECT_PNG_BIT_DEPTH)
      file(READ "${png}" depth_hex OFFSET 24 LIMIT 1 HEX)
      if(EXPECT_PNG_BIT_DEPTH STREQUAL "8" AND NOT depth_hex STREQUAL "08")
        message(FATAL_ERROR "expected 8-bit PNG (08) in ${png}, got ${depth_hex}")
      elseif(EXPECT_PNG_BIT_DEPTH STREQUAL "16" AND NOT depth_hex STREQUAL "10")
        message(FATAL_ERROR "expected 16-bit PNG (10) in ${png}, got ${depth_hex}")
      endif()
    endif()
  endforeach()
endif()

# 运行一次 oi_cli（默认 run，也可设 -DMODE=list 列出插件或 -DMODE=live 连续运行），检查退出码和输出。
# 由 tests/CMakeLists.txt 用 cmake -P 调用，参数用 -D 传入：
#   OI_CLI                 oi_cli 可执行文件
#   MODE                   可选：run（默认）、list 或 live
#   FLOW、IMAGE            MODE=run 时必填：流程文件和图片
#   STATION                MODE=live 时必填：工位文件
#   EXTRA_ARGS             MODE=run、list、live 时可选：附加参数，多个用 | 分隔
#   SAVE_DIR               MODE=live 时可选：存图目录（运行前先清空）
#   SEED_FILES             MODE=live 时可选：运行前在 SAVE_DIR 内创建的无关文件名（| 分隔），运行后须仍存在
#   EXPECT_LIVE_PNG_COUNT  MODE=live 时可选：期望 SAVE_DIR 中符合 live 命名规则的 .png 文件个数
#   EXPECT_PNG_BIT_DEPTH   MODE=live 时可选：期望每个匹配 PNG 的 IHDR 位深（8 或 16）
#   PLUGINS                插件目录
#   EXPECT_RC              期望的退出码
#   EXPECT_STDOUT          可选：标准输出必须匹配的正则
#   EXPECT_STDERR          可选：标准错误必须匹配的正则
if(NOT DEFINED MODE)
  set(MODE "run")
endif()
foreach(var OI_CLI PLUGINS EXPECT_RC)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "check_cli.cmake: ${var} is not set")
  endif()
endforeach()

set(extra_list)
if(DEFINED EXTRA_ARGS)
  string(REPLACE "|" ";" extra_list "${EXTRA_ARGS}")
endif()

if(MODE STREQUAL "run")
  foreach(var FLOW IMAGE)
    if(NOT DEFINED ${var})
      message(FATAL_ERROR "check_cli.cmake: ${var} is not set")
    endif()
  endforeach()
  execute_process(
    COMMAND "${OI_CLI}" run "${FLOW}" "${IMAGE}" --plugins "${PLUGINS}" ${extra_list}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    ENCODING UTF-8)
elseif(MODE STREQUAL "list")
  execute_process(
    COMMAND "${OI_CLI}" "${PLUGINS}" ${extra_list}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    ENCODING UTF-8)
elseif(MODE STREQUAL "live")
  if(NOT DEFINED STATION)
    message(FATAL_ERROR "check_cli.cmake: STATION is not set")
  endif()
  if(DEFINED SAVE_DIR)
    if(EXISTS "${SAVE_DIR}")
      file(REMOVE_RECURSE "${SAVE_DIR}")
    endif()
    if(DEFINED SEED_FILES)
      file(MAKE_DIRECTORY "${SAVE_DIR}")
      string(REPLACE "|" ";" seed_list "${SEED_FILES}")
      foreach(sf IN LISTS seed_list)
        file(WRITE "${SAVE_DIR}/${sf}" "unrelated file\n")
      endforeach()
    endif()
  endif()
  set(cmd "${OI_CLI}" live "${STATION}" --plugins "${PLUGINS}" ${extra_list})
  execute_process(
    COMMAND ${cmd}
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    ENCODING UTF-8)
else()
  message(FATAL_ERROR "check_cli.cmake: unknown MODE '${MODE}'")
endif()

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

if(MODE STREQUAL "live" AND DEFINED SAVE_DIR)
  if(DEFINED SEED_FILES)
    string(REPLACE "|" ";" seed_list "${SEED_FILES}")
    foreach(sf IN LISTS seed_list)
      if(NOT EXISTS "${SAVE_DIR}/${sf}")
        message(FATAL_ERROR "unrelated seed file was removed: ${SAVE_DIR}/${sf}")
      endif()
    endforeach()
  endif()
  if(DEFINED EXPECT_LIVE_PNG_COUNT)
    file(GLOB all_pngs "${SAVE_DIR}/*.png")
    set(matched_pngs "")
    foreach(p IN LISTS all_pngs)
      get_filename_component(fname "${p}" NAME)
      if(fname MATCHES "^[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]_[0-9][0-9][0-9][0-9][0-9][0-9]_[0-9][0-9][0-9]_.*_(PASS|FAIL|NONE|ERROR)\\.png$")
        list(APPEND matched_pngs "${p}")
      endif()
    endforeach()
    list(LENGTH matched_pngs png_count)
    if(NOT png_count EQUAL EXPECT_LIVE_PNG_COUNT)
      message(FATAL_ERROR
        "expected ${EXPECT_LIVE_PNG_COUNT} live PNG file(s) in ${SAVE_DIR}, found ${png_count}: ${matched_pngs}")
    endif()
    foreach(png IN LISTS matched_pngs)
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
endif()

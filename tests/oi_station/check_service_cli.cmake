# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 起真的 oi_station 程序（tests/CMakeLists.txt 里的 oi_station_check）：
#   cmake -DOI_STATION=<程序> -DPLUGINS=<插件目录> -DWORK_DIR=<目录> -P check_service_cli.cmake
# 在中文目录里写好工位文件和界面目录，用测试插件启动服务（端口由系统分配），--check 请求一次服务
# 信息就退出：检查退出码、打印出来的服务信息、工位文件读进来没有警告，以及审计日志里服务启动、退出
# 各一条。再试几种启动不了的情况：界面目录不在、--check 和 --auto-start 一起用、工位文件不在。

if(NOT OI_STATION OR NOT PLUGINS OR NOT WORK_DIR)
  message(FATAL_ERROR "OI_STATION, PLUGINS and WORK_DIR are required")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
set(ui "${WORK_DIR}/界面")
file(MAKE_DIRECTORY "${ui}")
file(WRITE "${ui}/index.html" "<!doctype html><title>OpenInspect</title>\n")
set(station "${WORK_DIR}/工位.json")
file(WRITE "${station}" [=[
{
  "format": "openinspect.station",
  "version": 1,
  "name": "一号线",
  "stations": [
    {"id": "top", "flow": "flow.json", "cameras": [{"driver": "acquire.aravis", "id": "cam1"}]}
  ]
}
]=])

# check(<名称> <期望退出码> <标准输出正则> <标准错误正则> <参数>...)
# 正则为空时不检查。标准输出放在 last_out 里给后面的检查用。
function(check name expect_rc out_regex err_regex)
  # 程序输出的是 UTF-8（Windows 上靠 oi_station.manifest），按 UTF-8 解码，不按控制台代码页。
  # 万一卡住，2 分钟后结束它，报超时，不等 CTest 的超时。
  execute_process(COMMAND "${OI_STATION}" ${ARGN}
    ENCODING UTF8
    TIMEOUT 120
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err)
  if(NOT "${rc}" STREQUAL "${expect_rc}")
    message(FATAL_ERROR
      "${name}: exit code ${rc}, expected ${expect_rc}\nstdout:\n${out}\nstderr:\n${err}")
  endif()
  if(NOT "${out_regex}" STREQUAL "" AND NOT "${out}" MATCHES "${out_regex}")
    message(FATAL_ERROR "${name}: stdout does not match '${out_regex}'\nstdout:\n${out}")
  endif()
  if(NOT "${err_regex}" STREQUAL "" AND NOT "${err}" MATCHES "${err_regex}")
    message(FATAL_ERROR "${name}: stderr does not match '${err_regex}'\nstderr:\n${err}")
  endif()
  set(last_out "${out}" PARENT_SCOPE)
  set(last_err "${err}" PARENT_SCOPE)
endfunction()

# 先打印监听的地址和界面的地址，最后一行是 check passed。
set(expect_out "listening on http://127\\.0\\.0\\.1:[0-9]+/api/v1/info\r?\n")
string(APPEND expect_out "user interface: http://127\\.0\\.0\\.1:[0-9]+/ .*\r?\ncheck passed\r?\n$")
check(check 0 "${expect_out}" ""
  "${station}" --plugins "${PLUGINS}" --port 0 --ui-dir "${ui}" --check)
if(last_err MATCHES "warning:")
  message(FATAL_ERROR "the station file was not read cleanly:\n${last_err}")
endif()
if(last_out MATCHES "Ctrl\\+C")
  message(FATAL_ERROR "--check must not tell the user to press Ctrl+C:\n${last_out}")
endif()

# 打印出来的服务信息（3.1）。
if(NOT last_out MATCHES "\n({[^\n]*})\r?\ncheck passed")
  message(FATAL_ERROR "no service information in the output:\n${last_out}")
endif()
set(info "${CMAKE_MATCH_1}")
string(JSON service GET "${info}" service)
string(JSON api_version GET "${info}" api_version)
string(JSON station_name GET "${info}" station_file_name)
string(JSON login_required GET "${info}" login_required)
string(JSON service_version GET "${info}" service_version)
if(NOT service STREQUAL "oi_station" OR NOT api_version EQUAL 1 OR
   NOT station_name STREQUAL "一号线" OR NOT login_required STREQUAL "OFF" OR
   NOT service_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "unexpected service information: ${info}")
endif()

# 审计日志：默认在工位文件旁边的 oi_station_data 里，服务启动、退出各一条。
set(audit "${WORK_DIR}/oi_station_data/audit.jsonl")
if(NOT EXISTS "${audit}")
  message(FATAL_ERROR "no audit log at ${audit}")
endif()
file(STRINGS "${audit}" lines ENCODING UTF-8)
list(LENGTH lines count)
if(NOT count EQUAL 2)
  message(FATAL_ERROR "${audit}: ${count} lines, expected 2:\n${lines}")
endif()
list(GET lines 0 start_line)
list(GET lines 1 stop_line)
string(JSON start_action GET "${start_line}" action)
string(JSON start_port GET "${start_line}" detail port)
string(JSON stop_action GET "${stop_line}" action)
string(JSON stop_target GET "${stop_line}" target)
if(NOT start_action STREQUAL "service.start" OR NOT start_port GREATER 0 OR
   NOT stop_action STREQUAL "service.stop" OR NOT stop_target MATCHES "工位\\.json$")
  message(FATAL_ERROR "unexpected audit log:\n${start_line}\n${stop_line}")
endif()

# 启动不了的情况。都在绑端口之前退出。
check(missing_ui 1 "" "user interface directory not found"
  "${station}" --plugins "${PLUGINS}" --port 0 --ui-dir "${WORK_DIR}/没有" --check)
check(check_and_auto_start 1 "" "--check cannot be combined with --auto-start"
  "${station}" --plugins "${PLUGINS}" --port 0 --check --auto-start)
check(missing_station 1 "" "station file not found"
  "${WORK_DIR}/没有.json" --plugins "${PLUGINS}" --port 0 --check)
# --log-file：启动和报错记录写进 UTF-8 中文路径的日志文件，带毫秒级本地时间前缀。
set(log_file "${WORK_DIR}/日志/服务.log")
check(check_with_log 0 "check passed" ""
  "${station}" --plugins "${PLUGINS}" --port 0 --log-file "${log_file}" --check)
if(NOT EXISTS "${log_file}")
  message(FATAL_ERROR "no log file at ${log_file}")
endif()
file(READ "${log_file}" log_text)
if(NOT log_text MATCHES "[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9] [0-9][0-9]:[0-9][0-9]:[0-9][0-9]\\.[0-9][0-9][0-9] oi_station .* listening on")
  message(FATAL_ERROR "unexpected log file contents:\n${log_text}")
endif()
check(missing_station_with_log 1 "" ""
  "${WORK_DIR}/没有.json" --plugins "${PLUGINS}" --port 0 --log-file "${log_file}" --check)
file(READ "${log_file}" log_text_after)
if(NOT log_text_after MATCHES "error: station file not found")
  message(FATAL_ERROR "missing error in log file:\n${log_text_after}")
endif()
if(NOT WIN32)
  check(service_not_windows 1 "" "only supported on Windows"
    "${station}" --plugins "${PLUGINS}" --service)
  check(install_not_windows 1 "" "only supported on Windows"
    --install-service "${station}" --plugins "${PLUGINS}")
  check(uninstall_not_windows 1 "" "only supported on Windows"
    --uninstall-service)
endif()
check(help 0 "" "--ui-dir <dir>.*--log-file <path>.*--service.*--install-service.*--uninstall-service" --help)
message(STATUS "oi_station --check OK")

# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 用真的 oi_station 程序管账号（tests/CMakeLists.txt 里的 oi_station_account_cli）：
#   cmake -DOI_STATION=<oi_station> -DWORK_DIR=<目录> -P check_account_cli.cmake
# 在中文目录里依次加账号、列账号，再试几种出错的命令行，检查退出码、输出，以及账号文件里只有
# 默认参数的 Argon2id 哈希、没有明文密码，改账号写了审计日志。标准输入是文件，所以密码只读一遍。
# 最后试几种不能启动服务的情况（监听别的地址却没有账号、账号文件不存在）。

if(NOT OI_STATION OR NOT WORK_DIR)
  message(FATAL_ERROR "OI_STATION and WORK_DIR are required")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
set(users "${WORK_DIR}/账号.json")
set(password "${WORK_DIR}/password.txt")
set(short_password "${WORK_DIR}/short.txt")
set(empty "${WORK_DIR}/empty.txt")
file(WRITE "${password}" "correct-horse-密码\n")
file(WRITE "${short_password}" "short\n")
file(WRITE "${empty}" "")
set(station "${WORK_DIR}/工位.json")
file(WRITE "${station}" "{\"format\": \"openinspect.station\", \"version\": 1, \"stations\": []}\n")
set(plugins "${WORK_DIR}/plugins")
file(MAKE_DIRECTORY "${plugins}")

# check(<名称> <标准输入文件> <期望退出码> <标准输出正则> <标准错误正则> <参数>...)
# 正则为空时不检查。
function(check name input expect_rc out_regex err_regex)
  # 程序输出的是 UTF-8（Windows 上靠 oi_station.manifest），按 UTF-8 解码，不按控制台代码页。
  execute_process(COMMAND "${OI_STATION}" ${ARGN}
    INPUT_FILE "${input}"
    ENCODING UTF8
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
endfunction()

check(list_missing "${empty}" 1 "" "users file not found"
  --users "${users}" --list-users)
check(add "${password}" 0 "added user '张三' \\(engineer\\)" ""
  --users "${users}" --add-user 张三 --role engineer)
check(add_second "${password}" 0 "added user 'li' \\(viewer\\)" ""
  --role viewer --add-user li --users "${users}")
check(list "${empty}" 0 "^张三  engineer\r?\nli  viewer\r?\n$" ""
  --users "${users}" --list-users)
check(add_again "${password}" 1 "" "already exists"
  --users "${users}" --add-user 张三 --role viewer)
check(short_password "${short_password}" 1 "" "at least 8 characters"
  --users "${users}" --add-user wang --role viewer)
check(no_password "${empty}" 1 "" "no password on standard input"
  --users "${users}" --set-password li)
check(no_role "${password}" 1 "" "--add-user needs --role"
  --users "${users}" --add-user wang)
check(extra_role "${empty}" 1 "" "--list-users does not take --role"
  --users "${users}" --list-users --role admin)
check(bad_role "${password}" 1 "" "--role must be viewer, engineer or admin"
  --users "${users}" --add-user wang --role root)
check(no_users "${password}" 1 "" "--add-user needs --users"
  --add-user wang --role viewer)
check(two_actions "${empty}" 1 "" "only one of"
  --users "${users}" --list-users --remove-user li)
check(with_station "${empty}" 1 "" "does not take a station file"
  station.json --users "${users}" --list-users)
check(with_service_option "${empty}" 1 "" "cannot be combined with --plugins"
  --users "${users}" --list-users --plugins plugins)
check(service_with_role "${empty}" 1 "" "--role is only used with --add-user and --set-role"
  station.json --plugins plugins --users "${users}" --role admin)
check(remove "${empty}" 0 "removed user 'li'" ""
  --users "${users}" --remove-user li)
check(set_role "${empty}" 0 "from engineer to admin" ""
  --users "${users}" --set-role 张三 --role admin --data-dir "${WORK_DIR}/审计")

# 服务：监听别的地址要有账号，账号文件要能读。都在绑端口之前退出。
check(lan_without_users "${empty}" 1 "" "needs a users file with at least one account"
  "${station}" --plugins "${plugins}" --listen 0.0.0.0 --port 0)
check(missing_users "${empty}" 1 "" "users file not found"
  "${station}" --plugins "${plugins}" --users "${WORK_DIR}/没有.json" --port 0)

file(READ "${users}" text)
if(text MATCHES "correct-horse")
  message(FATAL_ERROR "the users file contains a password:\n${text}")
endif()
if(NOT text MATCHES "\"name\": \"张三\"" OR NOT text MATCHES "\\$argon2id\\$v=19\\$m=65536,t=3,p=4\\$")
  message(FATAL_ERROR "unexpected users file:\n${text}")
endif()
if(text MATCHES "\"li\"")
  message(FATAL_ERROR "li was not removed:\n${text}")
endif()
# 审计日志：默认在账号文件旁边的 oi_station_data 里，--data-dir 另指的写在那里。命令行改的账号，
# user、role、client 都是 null；出错的命令和列账号不写。
# check_audit(<文件> <期望的条数> <第几条> <action> <target> <detail 的键> <detail 的值>)
function(check_audit file expect_count index action target detail_key detail_value)
  if(NOT EXISTS "${file}")
    message(FATAL_ERROR "no audit log at ${file}")
  endif()
  file(STRINGS "${file}" lines ENCODING UTF-8)
  list(LENGTH lines count)
  if(NOT count EQUAL expect_count)
    message(FATAL_ERROR "${file}: ${count} lines, expected ${expect_count}:\n${lines}")
  endif()
  list(GET lines ${index} line)
  string(JSON got_action GET "${line}" action)
  string(JSON got_target GET "${line}" target)
  string(JSON got_result GET "${line}" result)
  string(JSON got_detail GET "${line}" detail ${detail_key})
  string(JSON user_type TYPE "${line}" user)
  string(JSON role_type TYPE "${line}" role)
  string(JSON client_type TYPE "${line}" client)
  if(NOT got_action STREQUAL action OR NOT got_target STREQUAL target OR
     NOT got_result STREQUAL "ok" OR NOT got_detail STREQUAL detail_value OR
     NOT user_type STREQUAL "NULL" OR NOT role_type STREQUAL "NULL" OR
     NOT client_type STREQUAL "NULL")
    message(FATAL_ERROR "unexpected audit entry ${index} in ${file}:\n${line}")
  endif()
endfunction()

set(audit "${WORK_DIR}/oi_station_data/audit.jsonl")
check_audit("${audit}" 3 0 user.add 张三 role engineer)
check_audit("${audit}" 3 1 user.add li role viewer)
check_audit("${audit}" 3 2 user.remove li role viewer)
check_audit("${WORK_DIR}/审计/audit.jsonl" 1 0 user.set_role 张三 new_role admin)
file(READ "${audit}" audit_text)
if(audit_text MATCHES "correct-horse")
  message(FATAL_ERROR "the audit log contains a password:\n${audit_text}")
endif()
message(STATUS "oi_station account commands OK")

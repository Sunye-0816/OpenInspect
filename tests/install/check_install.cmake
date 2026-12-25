# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# cmake --install 装出来的目录能用（cmake/OiInstall.cmake，任务 025）。由 tests/CMakeLists.txt 用 cmake -P 调用，
# 参数用 -D 传入，列表用 | 分隔：
#   BUILD_DIR      编译目录
#   PREFIX         装到哪里（先清空）
#   CONFIG         多配置生成器的配置（Release 等），单配置时可以为空
#   EXE_SUFFIX     可执行文件的后缀（Windows 上是 .exe）
#   CORE_FILE      oi_core 的文件名
#   APPS           ON 时检查 oi_cli、oi_station
#   PLUGINS        每个插件的文件名
#   ORT_FILES      ONNX Runtime 的运行库和许可证的文件名，没打开时为空
#   OV_FILES       OpenVINO 的，同上
#   SSL_FILES      OpenSSL 的动态库（装在 bin/ 里），没打开时为空
#   OCR_FILES      文字识别的模型（相对 bin/plugins/ocr_models 的路径），没打开时为空
#   NOT_INSTALLED  不该装进去的文件（相对 PREFIX 的路径）
#   VCPKG_LICENSES 要有许可证（licenses/vcpkg/<包>/copyright）的 vcpkg 包，没用 vcpkg 时为空
#   PYTHON_FLOW    带 Python 算子的流程，用装好的 oi_cli 和 Python 跑一次；没装 Python 的运行环境时为空
#   PYTHON_IMAGE   跑它用的图片
foreach(var BUILD_DIR PREFIX CORE_FILE APPS)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "check_install.cmake: ${var} is not set")
  endif()
endforeach()
foreach(var PLUGINS ORT_FILES OV_FILES SSL_FILES OCR_FILES NOT_INSTALLED VCPKG_LICENSES)
  string(REPLACE "|" ";" ${var} "${${var}}")
endforeach()

file(REMOVE_RECURSE "${PREFIX}")
set(config_args)
if(CONFIG)
  set(config_args --config "${CONFIG}")
endif()
execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${BUILD_DIR}" --prefix "${PREFIX}" ${config_args}
  RESULT_VARIABLE rc
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "cmake --install failed (${rc}):\n${out}\n${err}")
endif()

set(missing)
macro(expect_file path)
  if(NOT EXISTS "${PREFIX}/${path}" OR IS_DIRECTORY "${PREFIX}/${path}")
    list(APPEND missing "${path}")
  endif()
endmacro()
expect_file("bin/${CORE_FILE}")
if(APPS)
  expect_file("bin/oi_cli${EXE_SUFFIX}")
  expect_file("bin/oi_station${EXE_SUFFIX}")
  expect_file("bin/python/openinspect/worker.py")
endif()
foreach(name IN LISTS PLUGINS)
  expect_file("bin/plugins/${name}")
endforeach()
foreach(name IN LISTS ORT_FILES)
  expect_file("bin/plugins/onnxruntime/${name}")
endforeach()
foreach(name IN LISTS OV_FILES)
  expect_file("bin/plugins/openvino/${name}")
endforeach()
foreach(name IN LISTS SSL_FILES)
  expect_file("bin/${name}")
endforeach()
foreach(name IN LISTS OCR_FILES)
  expect_file("bin/plugins/ocr_models/${name}")
endforeach()
expect_file("licenses/OpenInspect/LICENSE")
expect_file("licenses/OpenInspect/NOTICE")
expect_file("licenses/cpp-httplib/LICENSE")
if(ORT_FILES)
  expect_file("licenses/onnxruntime/LICENSE")
endif()
if(OV_FILES)
  expect_file("licenses/openvino/LICENSE")
endif()
if(SSL_FILES)
  expect_file("licenses/openssl/LICENSE.txt")
endif()
if(OCR_FILES)
  expect_file("licenses/pp-ocrv6/LICENSE")
endif()
if(PYTHON_FLOW)
  expect_file("licenses/cpython/LICENSE.txt")
  expect_file("licenses/cpython/LICENSES/sqlite.txt")
  expect_file("licenses/numpy/LICENSE.txt")
  expect_file("licenses/opencv-python-headless/LICENSE-3RD-PARTY.txt")
  expect_file("licenses/opencv-python-headless/LICENSES/harfbuzz.txt")
endif()
foreach(port IN LISTS VCPKG_LICENSES)
  expect_file("licenses/vcpkg/${port}/copyright")
endforeach()
if(missing)
  list(JOIN missing "\n  " text)
  message(FATAL_ERROR "missing from ${PREFIX}:\n  ${text}")
endif()

set(unexpected)
foreach(path IN LISTS NOT_INSTALLED)
  if(EXISTS "${PREFIX}/${path}")
    list(APPEND unexpected "${path}")
  endif()
endforeach()
if(unexpected)
  list(JOIN unexpected "\n  " text)
  message(FATAL_ERROR "should not be installed:\n  ${text}")
endif()

if(APPS)
  # 装好的 oi_cli 加载装好的全部插件：哪个插件找不到它要的库，oi_cli 就报 [plugin error] 并返回 1。
  execute_process(
    COMMAND "${PREFIX}/bin/oi_cli${EXE_SUFFIX}" "${PREFIX}/bin/plugins"
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    ENCODING UTF-8)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "installed oi_cli could not load the installed plugins (${rc}):\n${out}\n${err}")
  endif()
  # 推理后端能从插件旁边的 onnxruntime/、openvino/ 里加载运行库（行里写的是 available，不是 unavailable）。
  if(ORT_FILES AND NOT out MATCHES "infer\\.onnxruntime [^\n]* available ")
    message(FATAL_ERROR "infer.onnxruntime is not available in the installed tree:\n${out}\n${err}")
  endif()
  if(OV_FILES AND NOT out MATCHES "infer\\.openvino [^\n]* available ")
    message(FATAL_ERROR "infer.openvino is not available in the installed tree:\n${out}\n${err}")
  endif()

  if(PYTHON_FLOW)
    execute_process(
      COMMAND "${PREFIX}/bin/oi_cli${EXE_SUFFIX}" run "${PYTHON_FLOW}" "${PYTHON_IMAGE}"
              --plugins "${PREFIX}/bin/plugins"
      RESULT_VARIABLE rc
      OUTPUT_VARIABLE out
      ERROR_VARIABLE err
      ENCODING UTF-8)
    if(NOT rc EQUAL 0)
      message(FATAL_ERROR "installed oi_cli could not run a Python operator (${rc}):\n${out}\n${err}")
    endif()
  endif()

  # 装好的 oi_station 能启动（Windows 上缺 DLL 时进程起不来）。
  execute_process(
    COMMAND "${PREFIX}/bin/oi_station${EXE_SUFFIX}" --help
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
    ENCODING UTF-8)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "installed oi_station --help failed (${rc}):\n${out}\n${err}")
  endif()
endif()
message(STATUS "install tree in ${PREFIX} is complete")

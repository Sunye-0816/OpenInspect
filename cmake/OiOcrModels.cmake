# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 文字识别的模型 PP-OCRv6（百度 PaddleOCR 发布，Apache-2.0，任务 037）：下载、校验 SHA256，放到插件旁边，随程序带。
# 只在 OI_WITH_OCR_MODELS=ON 时由根 CMakeLists.txt 引入（打安装包时打开）；登记见 third_party/dependencies.json。
#
# 每一档有找字（det）和读字（rec）两个模型，一共 6 个，约 176 MB。模型文件不进仓库；model.json 在
# third_party/pp-ocrv6/<模型>/ 里，由 tools/make_ocr_model_meta.py 按官方的 inference.yml 生成。
#
# 编译目录和装出来的目录里一样，read.ocr 从插件自己所在的目录找：
#   bin/plugins/ocr_models/<模型>/model.onnx、model.json
# cmake --install 的组件是 ocr。
#
# 缓存变量：
#   OI_OCR_MODELS_DOWNLOAD_DIR  下载的目录，默认 <构建目录>/_deps/ocr_models，几个构建目录可以共用。离线编译时先把官方的
#                               inference.onnx 改名为 <模型>.onnx 放进去，SHA256 对得上就不下载。

# 模型、Hugging Face 上的版本（提交号）和 inference.onnx 的 SHA256。换版本时一起改，重新生成 model.json，并更新
# third_party/dependencies.json。
set(_oi_ocr_models
  PP-OCRv6_tiny_det 2ba1506c0380b8f0b03dd142459aac66d4421f6c
    193bab7a04fca699a6c82e6abb5b81bdb28177f0abd4062552b04908dafb19f8
  PP-OCRv6_tiny_rec 2612ab37152ae0a677521bae4e1e3d4fb4cf7c30
    9ef676d6ed3c88256a2d92c640c44f25b0c40947e111b14b8be8f594091563e6
  PP-OCRv6_small_det 28fe5895c24fd108c19eb3e8479f4ab385fbfc62
    d73e0058b7a8086bbd57f3d10b8bcd4ff95363f67e06e2762b5e814fe9c9410e
  PP-OCRv6_small_rec b8f84f0b80c529de40b4fbb3544b84fa7233a513
    5435fd747c9e0efe15a96d0b378d5bd157e9492ed8fd80edf08f30d02fa24634
  PP-OCRv6_medium_det 61323801669c338b7891481ec7bac61ce31b576a
    eb13b44b25bb36f89528b68720af8a61d9cf381176107f465db1757b65d086e1
  PP-OCRv6_medium_rec 50c7eacafc52fa7bcf4194e8cd08e46f8558504b
    9c09abf0957f7968c7586464b7397b84ad2387a0497a351af40e9acc71b673ba)

set(OI_OCR_MODELS_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/ocr_models" CACHE PATH
    "Directory where the PP-OCRv6 models are downloaded")

# 下载一个文件并校验。已经下载过的也要重新校验，校验不过就重新下载。网络断了再试两次。
function(_oi_ocr_fetch url sha256 path)
  if(EXISTS "${path}")
    file(SHA256 "${path}" actual)
    if(actual STREQUAL sha256)
      return()
    endif()
    file(REMOVE "${path}")
  endif()
  file(MAKE_DIRECTORY "${OI_OCR_MODELS_DOWNLOAD_DIR}")
  message(STATUS "Downloading ${url}")
  foreach(attempt RANGE 1 3)
    file(DOWNLOAD "${url}" "${path}.part" TLS_VERIFY ON STATUS status)
    list(GET status 0 code)
    if(code EQUAL 0)
      break()
    endif()
  endforeach()
  if(NOT code EQUAL 0)
    list(GET status 1 error)
    file(REMOVE "${path}.part")
    message(FATAL_ERROR "Failed to download ${url}: ${error}")
  endif()
  file(SHA256 "${path}.part" actual)
  if(NOT actual STREQUAL sha256)
    file(REMOVE "${path}.part")
    message(FATAL_ERROR "SHA256 mismatch for ${url}: expected ${sha256}, got ${actual}")
  endif()
  file(RENAME "${path}.part" "${path}")
endfunction()

set(OI_OCR_MODEL_FILES)
set(_oi_ocr_commands)
while(_oi_ocr_models)
  list(POP_FRONT _oi_ocr_models _oi_ocr_name _oi_ocr_revision _oi_ocr_sha256)
  set(_oi_ocr_onnx "${OI_OCR_MODELS_DOWNLOAD_DIR}/${_oi_ocr_name}.onnx")
  set(_oi_ocr_meta "${PROJECT_SOURCE_DIR}/third_party/pp-ocrv6/${_oi_ocr_name}/model.json")
  _oi_ocr_fetch(
    "https://huggingface.co/PaddlePaddle/${_oi_ocr_name}_onnx/resolve/${_oi_ocr_revision}/inference.onnx"
    ${_oi_ocr_sha256} "${_oi_ocr_onnx}")

  set(_oi_ocr_output "${OI_PLUGIN_OUTPUT_DIR}/ocr_models/${_oi_ocr_name}")
  list(APPEND _oi_ocr_commands
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_oi_ocr_output}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_oi_ocr_onnx}" "${_oi_ocr_output}/model.onnx"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_oi_ocr_meta}" "${_oi_ocr_output}/model.json")
  # 测试按这个列表查装出来的目录（tests/CMakeLists.txt）。
  list(APPEND OI_OCR_MODEL_FILES "${_oi_ocr_name}/model.onnx" "${_oi_ocr_name}/model.json")

  install(FILES "${_oi_ocr_onnx}" DESTINATION ${OI_INSTALL_PLUGIN_DIR}/ocr_models/${_oi_ocr_name}
          RENAME model.onnx COMPONENT ocr)
  install(FILES "${_oi_ocr_meta}" DESTINATION ${OI_INSTALL_PLUGIN_DIR}/ocr_models/${_oi_ocr_name}
          COMPONENT ocr)
endwhile()
add_custom_target(oi_ocr_models ALL ${_oi_ocr_commands}
  COMMENT "Copying the PP-OCRv6 models" VERBATIM)
message(STATUS "PP-OCRv6 models: ${OI_OCR_MODELS_DOWNLOAD_DIR}")

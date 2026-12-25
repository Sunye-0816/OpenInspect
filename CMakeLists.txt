cmake_minimum_required(VERSION 3.21)
# C 只用来编带源码进来的第三方 C 代码（third_party/sqlite，任务 026），本项目自己的代码一律是 C++17。
# 要在根目录启用：用到 C 的静态库会链接进别的目录里的程序和测试。
project(OpenInspect VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OI_BUILD_TESTS "Build unit tests" ON)
option(OI_BUILD_PLUGINS "Build bundled plugins" ON)
option(OI_BUILD_APPS "Build command-line tools" ON)
option(OI_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(OI_WITH_OPENCV "Build OpenCV-based plugins and tests (OpenCV from vcpkg, see AGENTS.md)" OFF)
option(OI_WITH_ONNXRUNTIME
  "Build the ONNX Runtime inference backend (downloads the official package, see AGENTS.md)" OFF)
option(OI_WITH_ARAVIS
  "Build the Aravis GigE Vision camera driver and tests (Aravis from vcpkg, see AGENTS.md)" OFF)
option(OI_WITH_OPENVINO
  "Build the OpenVINO inference backend (downloads the official PyPI wheel, see AGENTS.md)" OFF)
option(OI_WITH_TENSORRT
  "Build the TensorRT for RTX inference backend (downloads NVIDIA's SDK, see AGENTS.md)" OFF)
option(OI_WITH_OPENSSL
  "Build HTTPS and OPC UA encryption into oi_station (downloads OpenSSL from conda-forge, see AGENTS.md)" OFF)
option(OI_WITH_TRAINING_TOOLS
  "Install the training tools and uv for oi_station --training-tools (downloads uv, see AGENTS.md)" OFF)
option(OI_WITH_OCR_MODELS
  "Ship the PP-OCRv6 text recognition models (downloads about 176 MB, see AGENTS.md)" OFF)
option(OI_WITH_PYTHON
  "Ship the Python runtime for Python operators (downloads CPython, numpy and OpenCV, see AGENTS.md)" OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(OI_PLUGIN_OUTPUT_DIR ${CMAKE_BINARY_DIR}/bin/plugins)
foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
  string(TOUPPER ${cfg} CFG)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CFG} ${CMAKE_BINARY_DIR}/bin)
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${CFG} ${CMAKE_BINARY_DIR}/bin)
endforeach()

if(MSVC)
  add_compile_options(/W4 /utf-8 /permissive-)
  if(OI_WARNINGS_AS_ERRORS)
    add_compile_options(/WX)
  endif()
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
  if(OI_WARNINGS_AS_ERRORS)
    add_compile_options(-Werror)
  endif()
endif()

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
# 安装规则（cmake --install，任务 025）：要在建任何目标之前包含，RPATH 的设置才对所有目标起作用。
include(OiInstall)
include(OiPlugin)
include(OiThirdParty)

add_subdirectory(core)

# 核心不依赖 OpenCV 和 Eigen；只有打开 OI_WITH_OPENCV 时才查找它们（都来自 vcpkg.json 的 opencv
# feature），供插件和相关测试使用。
if(OI_WITH_OPENCV)
  find_package(OpenCV CONFIG REQUIRED COMPONENTS core imgproc imgcodecs calib3d)
  message(STATUS "OpenCV ${OpenCV_VERSION}: ${OpenCV_DIR}")
  find_package(Eigen3 CONFIG REQUIRED)
  message(STATUS "Eigen ${Eigen3_VERSION}: ${Eigen3_DIR}")
endif()

# ONNX Runtime 用官方预编译包：配置时下载并校验 SHA256，插件运行时按完整路径加载（cmake/OiOnnxRuntime.cmake）。
if(OI_WITH_ONNXRUNTIME)
  include(OiOnnxRuntime)
endif()

# OpenVINO 用 Intel 发布在 PyPI 上的 wheel：配置时下载并校验 SHA256，插件只用 C 接口，运行时按完整路径加载
# （cmake/OiOpenVINO.cmake）。
if(OI_WITH_OPENVINO)
  include(OiOpenVINO)
endif()

# TensorRT for RTX 用 NVIDIA 官网的开发包：配置时下载并校验 SHA256，只用头文件，运行库由用户自己装（cmake/OiTensorRT.cmake）。
if(OI_WITH_TENSORRT)
  include(OiTensorRT)
endif()

# Aravis 和 GLib 来自 vcpkg.json 的 camera 特性，LGPL，只能动态链接（cmake/OiAravis.cmake）。
if(OI_WITH_ARAVIS)
  include(OiAravis)
endif()

# OpenSSL 用 conda-forge 编好的包：配置时下载并校验 SHA256，只给 oi_station 用，随程序带动态库（cmake/OiOpenSSL.cmake）。
if(OI_WITH_OPENSSL)
  include(OiOpenSSL)
endif()

# 装训练环境要用的训练工具和 uv，只在打安装包时打开（cmake/OiTrainingTools.cmake）。
if(OI_WITH_TRAINING_TOOLS)
  include(OiTrainingTools)
endif()

# 文字识别的模型 PP-OCRv6：配置时下载并校验 SHA256，放到插件旁边，只在打安装包或要用真模型试时打开（cmake/OiOcrModels.cmake）。
if(OI_WITH_OCR_MODELS)
  include(OiOcrModels)
endif()

# 跑 Python 算子的运行环境：配置时下载 CPython、numpy、OpenCV 并校验 SHA256，拼到 bin/python/runtime/（cmake/OiPythonRuntime.cmake）。
if(OI_WITH_PYTHON)
  include(OiPythonRuntime)
endif()

if(OI_BUILD_PLUGINS)
  add_custom_target(oi_plugins)
  add_subdirectory(plugins)
endif()

if(OI_BUILD_APPS)
  add_subdirectory(apps)
endif()

# cmake --install：核心、程序、许可证和界面；插件在 oi_add_plugin 里装（cmake/OiInstall.cmake）。
oi_install_binary(oi_core ${OI_INSTALL_BIN_DIR} core)
if(OI_BUILD_APPS)
  oi_install_binary(oi_cli ${OI_INSTALL_BIN_DIR} core)
  oi_install_binary(oi_station ${OI_INSTALL_BIN_DIR} core)
endif()
oi_install_project_files()

if(OI_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

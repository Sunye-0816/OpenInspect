# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 训练工具：装出 oi_station --training-tools 要的目录，里面是 python/oi_tools 和 uv。只在
# OI_WITH_TRAINING_TOOLS=ON 时由根 CMakeLists.txt 引入（打安装包时打开）；登记见 third_party/dependencies.json。
#
# uv 是下载 Python、装包的命令行程序（MIT OR Apache-2.0）。训练电脑上的服务用它装训练环境，工控机不带。取 PyPI 上的
# wheel：发布后不能替换，SHA256 由 PyPI 公布。只解压程序本身、两份许可证和它编进去的 Rust 包的清单（SBOM）。
# 不链接、不改它的代码。
#
# cmake --install 的组件 training：
#   training/oi_tools/   训练程序和包清单 training_packages.json
#   training/uv.exe      别的系统上是 uv
#   licenses/uv/         许可证和 SBOM
#
# 缓存变量：
#   OI_UV_DOWNLOAD_DIR  下载和解压的目录，默认 <构建目录>/_deps/uv，几个构建目录可以共用。

set(OI_UV_VERSION 0.14.0)

# PyPI 上 uv 0.14.0 的 wheel 和它们的 SHA256（来自 PyPI 的 JSON 接口）。升级版本时一起改，并更新
# third_party/dependencies.json。
set(_oi_uv_pypi "https://files.pythonhosted.org/packages")
set(_oi_uv_url_win-x64
  "${_oi_uv_pypi}/bf/58/06a44d31faa6c149eb8ff52b5f8788a1a7ab49a99600d648c49c96d0f53d/uv-0.14.0-py3-none-win_amd64.whl")
set(_oi_uv_sha256_win-x64 bf2aa77b0798ddc74520593c4a89f37deca603761eec08a792587a934f42ecb3)
set(_oi_uv_url_osx-arm64
  "${_oi_uv_pypi}/4f/b6/53273f03693939d28b735d44d37dadd578187efefab8f91e1b3fdfb5dbfe/uv-0.14.0-py3-none-macosx_11_0_arm64.whl")
set(_oi_uv_sha256_osx-arm64 facb765f1064d5831935155ff350e181a691aeb57671edac3df03e4fc19c43ee)
set(_oi_uv_url_linux-x64
  "${_oi_uv_pypi}/82/2e/71128f4d8235d7d82560f0c9ab305f26880a2122e4402f464dff7aae14f1/uv-0.14.0-py3-none-manylinux2014_x86_64.manylinux_2_17_x86_64.whl")
set(_oi_uv_sha256_linux-x64 db600d1278ae358b79cad74f956e1e147a9d234303dbf67c2749bb9f0446bb66)

set(OI_UV_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/uv" CACHE PATH
    "Directory where the uv wheel is downloaded and extracted")

# 目标平台。
set(_oi_uv_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  set(_oi_uv_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(_oi_uv_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
string(TOLOWER "${_oi_uv_arch}" _oi_uv_arch)
set(_oi_uv_program uv)
if(WIN32 AND _oi_uv_arch MATCHES "^(x64|amd64|x86_64)$")
  set(_oi_uv_platform win-x64)
  set(_oi_uv_program uv.exe)
elseif(APPLE AND _oi_uv_arch STREQUAL "arm64")
  set(_oi_uv_platform osx-arm64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_uv_arch MATCHES "^(x86_64|amd64)$")
  set(_oi_uv_platform linux-x64)
else()
  message(FATAL_ERROR "The training tools are only set up for Windows x64, macOS arm64 and Linux x86_64, "
                      "not ${CMAKE_SYSTEM_NAME} ${_oi_uv_arch}. Turn OI_WITH_TRAINING_TOOLS off.")
endif()

set(_oi_uv_url "${_oi_uv_url_${_oi_uv_platform}}")
set(_oi_uv_sha256 "${_oi_uv_sha256_${_oi_uv_platform}}")
get_filename_component(_oi_uv_archive_name "${_oi_uv_url}" NAME)
set(_oi_uv_archive "${OI_UV_DOWNLOAD_DIR}/${_oi_uv_archive_name}")
set(_oi_uv_root "${OI_UV_DOWNLOAD_DIR}/uv-${OI_UV_VERSION}-${_oi_uv_platform}")
set(_oi_uv_info "uv-${OI_UV_VERSION}.dist-info")
set(_oi_uv_binary "uv-${OI_UV_VERSION}.data/scripts/${_oi_uv_program}")

# 已经下载过的 wheel 也要重新校验，校验不过就重新下载。
if(EXISTS "${_oi_uv_archive}")
  file(SHA256 "${_oi_uv_archive}" _oi_uv_actual)
  if(NOT _oi_uv_actual STREQUAL _oi_uv_sha256)
    file(REMOVE "${_oi_uv_archive}")
  endif()
endif()
if(NOT EXISTS "${_oi_uv_archive}")
  file(MAKE_DIRECTORY "${OI_UV_DOWNLOAD_DIR}")
  message(STATUS "Downloading uv ${OI_UV_VERSION}: ${_oi_uv_url}")
  file(DOWNLOAD "${_oi_uv_url}" "${_oi_uv_archive}.part" TLS_VERIFY ON STATUS _oi_uv_status)
  list(GET _oi_uv_status 0 _oi_uv_code)
  if(NOT _oi_uv_code EQUAL 0)
    list(GET _oi_uv_status 1 _oi_uv_error)
    file(REMOVE "${_oi_uv_archive}.part")
    message(FATAL_ERROR "Failed to download ${_oi_uv_url}: ${_oi_uv_error}")
  endif()
  file(SHA256 "${_oi_uv_archive}.part" _oi_uv_actual)
  if(NOT _oi_uv_actual STREQUAL _oi_uv_sha256)
    file(REMOVE "${_oi_uv_archive}.part")
    message(FATAL_ERROR "SHA256 mismatch for ${_oi_uv_archive_name}: expected ${_oi_uv_sha256}, "
                        "got ${_oi_uv_actual}")
  endif()
  file(RENAME "${_oi_uv_archive}.part" "${_oi_uv_archive}")
endif()
file(REMOVE_RECURSE "${_oi_uv_root}")
file(ARCHIVE_EXTRACT INPUT "${_oi_uv_archive}" DESTINATION "${_oi_uv_root}"
     PATTERNS "${_oi_uv_binary}" "${_oi_uv_info}/licenses" "${_oi_uv_info}/sboms")

set(_oi_uv_notices "${_oi_uv_info}/licenses/LICENSE-APACHE" "${_oi_uv_info}/licenses/LICENSE-MIT"
                   "${_oi_uv_info}/sboms/uv.cyclonedx.json")
list(TRANSFORM _oi_uv_notices PREPEND "${_oi_uv_root}/")
foreach(file IN LISTS _oi_uv_notices ITEMS "${_oi_uv_root}/${_oi_uv_binary}")
  if(NOT EXISTS "${file}")
    message(FATAL_ERROR "${_oi_uv_archive_name} has no ${file}")
  endif()
endforeach()

set(OI_INSTALL_TRAINING_DIR training)
install(PROGRAMS "${_oi_uv_root}/${_oi_uv_binary}"
        DESTINATION ${OI_INSTALL_TRAINING_DIR} COMPONENT training)
install(FILES ${_oi_uv_notices} DESTINATION ${OI_INSTALL_LICENSE_DIR}/uv COMPONENT training)
install(DIRECTORY "${PROJECT_SOURCE_DIR}/python/oi_tools"
        DESTINATION ${OI_INSTALL_TRAINING_DIR} COMPONENT training
        FILES_MATCHING PATTERN "*.py" PATTERN "*.json"
        PATTERN "__pycache__" EXCLUDE)
message(STATUS "Training tools: uv ${OI_UV_VERSION}")

# OpenVINO 运行库：下载 Intel 发布在 PyPI 上的 openvino wheel，校验 SHA256，只解压要用的文件，
# 提供给推理后端插件。只在 OI_WITH_OPENVINO=ON 时由根 CMakeLists.txt 引入；登记见 third_party/dependencies.json。
#
# 为什么用 wheel：wheel 里有完整的 C/C++ 头文件和运行库，PyPI 上的文件发布后不能替换，SHA256 由 PyPI 公布，
# 而且三个平台的 CI 和云端编译环境都能下载。wheel 按 Python 版本分包，里面的 C 运行库相同，这里固定用 cp312 的包，
# 只用其中的 C 接口头文件、运行库和许可证，不用 Python 部分。
#
# 插件不在链接时依赖 OpenVINO：只用 C 接口（openvino/c/openvino.h，不受编译器、Debug/Release 运行库的影响），
# 运行时用 oi::loadLibrary 按完整路径加载插件旁边 openvino/ 目录里的 C 运行库，再用 oi::findSymbol 取函数
# （见 oi/platform.h）。OpenVINO 的 C/C++ 运行库没有遥测：前端里只有一个供 Python 转换工具挂接的回调接口。
#
# 提供：
#   oi::openvino_headers
#       只有 C 接口头文件的接口目标。头文件按系统头文件引入（不受警告即错误影响），并定义
#       OI_OPENVINO_VERSION（例如 "2026.5.0"）和 OI_OPENVINO_C_LIBRARY_NAME（要加载的文件名）。
#   oi_copy_openvino_runtime(<目标>)
#       构建 <目标> 之后，把运行库和许可证复制到 <目标所在目录>/openvino/。
#
# 复制的运行库：OpenVINO 核心、C 接口、ONNX 和 IR 前端、CPU 插件（x86 上是 intel_cpu，ARM 上是 arm_cpu）、
# x86 上的 Intel 显卡插件和它的 cache.json（显卡插件要用显卡驱动带的 OpenCL，没有驱动时只是用不了 GPU），
# 以及 oneTBB（tbb、tbbbind、tbbmalloc）和 hwloc（Windows 上 hwloc 已静态链接进 tbbbind）。
# 不复制 NPU、AUTO、HETERO 插件和其它框架的前端。
#
# 缓存变量：
#   OI_OPENVINO_DOWNLOAD_DIR  下载和解压的目录，默认 <构建目录>/_deps/openvino，几个构建目录可以共用。
#   OI_OPENVINO_ROOT          已经解压好的 wheel 目录（里面有 openvino/ 和 openvino-<版本>.dist-info/），
#                             离线编译用。设置后不下载，也不校验。

set(OI_OPENVINO_VERSION 2026.5.0)

# PyPI 上 openvino 2026.5.0（构建号 23836）cp312 的 wheel 和它们的 SHA256（来自 PyPI 的 JSON 接口）。
# 升级版本时一起改，并更新 third_party/dependencies.json。
set(_oi_ov_pypi "https://files.pythonhosted.org/packages")
set(_oi_ov_url_win-x64
  "${_oi_ov_pypi}/80/1d/8f02b1cbe13ba4b6479db1f7c2658bb55507d7f0afde616ded73eee71023/openvino-2026.5.0-23836-cp312-cp312-win_amd64.whl")
set(_oi_ov_sha256_win-x64 230875c405c223e425bf979db09637f37e44cefe2897f5909c75a1a07b6a5c36)
set(_oi_ov_url_osx-arm64
  "${_oi_ov_pypi}/f0/e6/70a1968be1dc55eac846553615f7e934ad1cfd53c63d95cbdbef2e5724c7/openvino-2026.5.0-23836-cp312-cp312-macosx_11_0_arm64.whl")
set(_oi_ov_sha256_osx-arm64 5610695f573834690d0ffe519dad048b10bf5a2ac482c24d0185fdaf534f2a5b)
set(_oi_ov_url_linux-x64
  "${_oi_ov_pypi}/bf/8e/5e8e7909ba473e5f1af07d0027daa903e7d81706a2cfac3acb8b070e884e/openvino-2026.5.0-23836-cp312-cp312-manylinux_2_28_x86_64.whl")
set(_oi_ov_sha256_linux-x64 8b179ce58daa77b753e9fd50ca3029c9bbdf0bda073362bdd572bbaab39f6b68)
set(_oi_ov_url_linux-aarch64
  "${_oi_ov_pypi}/c3/c8/8bc63f8637a9e76874f48faa4177d0a98740ff5d6b4247c36b06481ed359/openvino-2026.5.0-23836-cp312-cp312-manylinux_2_35_aarch64.whl")
set(_oi_ov_sha256_linux-aarch64 2e4f8d51b009ee5a363037399bf443b7297781a471435c1a1866c83ef4886d9c)

set(OI_OPENVINO_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/openvino" CACHE PATH
    "Directory where the OpenVINO wheel is downloaded and extracted")
set(OI_OPENVINO_ROOT "" CACHE PATH
    "An already extracted OpenVINO wheel (offline builds); skips download and SHA256 check")

# 目标平台。
set(_oi_ov_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  set(_oi_ov_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(_oi_ov_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
string(TOLOWER "${_oi_ov_arch}" _oi_ov_arch)
set(_oi_ov_platform "")
if(WIN32 AND _oi_ov_arch MATCHES "^(x64|amd64|x86_64)$")
  set(_oi_ov_platform win-x64)
elseif(APPLE AND _oi_ov_arch STREQUAL "arm64")
  set(_oi_ov_platform osx-arm64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_ov_arch MATCHES "^(x86_64|amd64)$")
  set(_oi_ov_platform linux-x64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_ov_arch MATCHES "^(aarch64|arm64)$")
  set(_oi_ov_platform linux-aarch64)
endif()
if(NOT _oi_ov_platform)
  message(FATAL_ERROR
    "OpenVINO ${OI_OPENVINO_VERSION} is only set up for Windows x64, macOS arm64, Linux x86_64 and "
    "aarch64, not ${CMAKE_SYSTEM_NAME} ${_oi_ov_arch}. Turn OI_WITH_OPENVINO off.")
endif()

if(OI_OPENVINO_ROOT)
  set(_oi_ov_root "${OI_OPENVINO_ROOT}")
  file(GLOB _oi_ov_dist_info LIST_DIRECTORIES true "${_oi_ov_root}/openvino-*.dist-info")
  list(LENGTH _oi_ov_dist_info _oi_ov_dist_info_count)
  if(NOT _oi_ov_dist_info_count EQUAL 1)
    message(FATAL_ERROR "${_oi_ov_root} must contain exactly one openvino-<version>.dist-info directory")
  endif()
  get_filename_component(_oi_ov_dist_info_name "${_oi_ov_dist_info}" NAME)
  string(REGEX REPLACE "^openvino-(.*)\\.dist-info$" "\\1" OI_OPENVINO_VERSION "${_oi_ov_dist_info_name}")
else()
  set(_oi_ov_url "${_oi_ov_url_${_oi_ov_platform}}")
  set(_oi_ov_sha256 "${_oi_ov_sha256_${_oi_ov_platform}}")
  get_filename_component(_oi_ov_archive_name "${_oi_ov_url}" NAME)
  set(_oi_ov_archive "${OI_OPENVINO_DOWNLOAD_DIR}/${_oi_ov_archive_name}")
  set(_oi_ov_root "${OI_OPENVINO_DOWNLOAD_DIR}/openvino-${OI_OPENVINO_VERSION}-${_oi_ov_platform}")
endif()

# 动态库的版本后缀：2026.5.0 -> 2650。
if(NOT OI_OPENVINO_VERSION MATCHES "^20([0-9][0-9])\\.([0-9]+)\\.([0-9]+)$")
  message(FATAL_ERROR "Unexpected OpenVINO version '${OI_OPENVINO_VERSION}'")
endif()
set(_oi_ov_so "${CMAKE_MATCH_1}${CMAKE_MATCH_2}${CMAKE_MATCH_3}")

# 要复制的运行库（wheel 里 openvino/libs/ 下的文件名）和要加载的 C 运行库。
if(_oi_ov_platform STREQUAL "win-x64")
  set(_oi_ov_libs openvino.dll openvino_c.dll openvino_onnx_frontend.dll openvino_ir_frontend.dll
                  openvino_intel_cpu_plugin.dll openvino_intel_gpu_plugin.dll cache.json
                  tbb12.dll tbbbind_2_5.dll tbbmalloc.dll)
  set(OI_OPENVINO_C_LIBRARY_NAME openvino_c.dll)
elseif(_oi_ov_platform STREQUAL "osx-arm64")
  set(_oi_ov_libs libopenvino.${_oi_ov_so}.dylib libopenvino_c.${_oi_ov_so}.dylib
                  libopenvino_onnx_frontend.${_oi_ov_so}.dylib libopenvino_ir_frontend.${_oi_ov_so}.dylib
                  libopenvino_arm_cpu_plugin.so
                  libtbb.12.dylib libtbbbind_2_5.3.dylib libtbbmalloc.2.dylib libhwloc.dylib)
  set(OI_OPENVINO_C_LIBRARY_NAME libopenvino_c.${_oi_ov_so}.dylib)
else()
  set(_oi_ov_libs libopenvino.so.${_oi_ov_so} libopenvino_c.so.${_oi_ov_so}
                  libopenvino_onnx_frontend.so.${_oi_ov_so} libopenvino_ir_frontend.so.${_oi_ov_so}
                  libtbb.so.12 libtbbbind_2_5.so.3 libtbbmalloc.so.2 libhwloc.so.15)
  if(_oi_ov_platform STREQUAL "linux-x64")
    list(APPEND _oi_ov_libs libopenvino_intel_cpu_plugin.so libopenvino_intel_gpu_plugin.so cache.json)
  else()
    list(APPEND _oi_ov_libs libopenvino_arm_cpu_plugin.so)
  endif()
  set(OI_OPENVINO_C_LIBRARY_NAME libopenvino_c.so.${_oi_ov_so})
endif()
set(_oi_ov_license_dir "openvino-${OI_OPENVINO_VERSION}.dist-info/licenses")
set(_oi_ov_license_files LICENSE licensing/runtime-third-party-programs.txt
                         licensing/onednn_third-party-programs.txt licensing/onetbb_third-party-programs.txt)

if(NOT OI_OPENVINO_ROOT)
  # 解压完成后写一个标记文件，下次配置时直接用。
  set(_oi_ov_stamp "${_oi_ov_root}/.oi-sha256")
  set(_oi_ov_ready FALSE)
  if(EXISTS "${_oi_ov_stamp}")
    file(READ "${_oi_ov_stamp}" _oi_ov_stamp_value)
    if(_oi_ov_stamp_value STREQUAL _oi_ov_sha256)
      set(_oi_ov_ready TRUE)
    endif()
  endif()

  if(NOT _oi_ov_ready)
    # 已经下载过的 wheel 也要重新校验，校验不过就重新下载。
    if(EXISTS "${_oi_ov_archive}")
      file(SHA256 "${_oi_ov_archive}" _oi_ov_actual)
      if(NOT _oi_ov_actual STREQUAL _oi_ov_sha256)
        file(REMOVE "${_oi_ov_archive}")
      endif()
    endif()
    if(NOT EXISTS "${_oi_ov_archive}")
      file(MAKE_DIRECTORY "${OI_OPENVINO_DOWNLOAD_DIR}")
      message(STATUS "Downloading OpenVINO ${OI_OPENVINO_VERSION}: ${_oi_ov_url}")
      file(DOWNLOAD "${_oi_ov_url}" "${_oi_ov_archive}.part" TLS_VERIFY ON STATUS _oi_ov_status)
      list(GET _oi_ov_status 0 _oi_ov_code)
      if(NOT _oi_ov_code EQUAL 0)
        list(GET _oi_ov_status 1 _oi_ov_error)
        file(REMOVE "${_oi_ov_archive}.part")
        message(FATAL_ERROR "Failed to download ${_oi_ov_url}: ${_oi_ov_error}\n"
                            "For offline builds pass an extracted wheel as -DOI_OPENVINO_ROOT=<dir>.")
      endif()
      file(SHA256 "${_oi_ov_archive}.part" _oi_ov_actual)
      if(NOT _oi_ov_actual STREQUAL _oi_ov_sha256)
        file(REMOVE "${_oi_ov_archive}.part")
        message(FATAL_ERROR "SHA256 mismatch for ${_oi_ov_archive_name}: expected "
                            "${_oi_ov_sha256}, got ${_oi_ov_actual}")
      endif()
      file(RENAME "${_oi_ov_archive}.part" "${_oi_ov_archive}")
    endif()

    # 只解压用得到的文件：C 接口头文件、要复制的运行库和许可证。wheel 就是 zip 压缩包。
    file(REMOVE_RECURSE "${_oi_ov_root}")
    set(_oi_ov_patterns openvino/include/openvino/c)
    foreach(item IN LISTS _oi_ov_libs)
      list(APPEND _oi_ov_patterns "openvino/libs/${item}")
    endforeach()
    foreach(item IN LISTS _oi_ov_license_files)
      list(APPEND _oi_ov_patterns "${_oi_ov_license_dir}/${item}")
    endforeach()
    file(ARCHIVE_EXTRACT INPUT "${_oi_ov_archive}" DESTINATION "${_oi_ov_root}" PATTERNS ${_oi_ov_patterns})
    file(WRITE "${_oi_ov_stamp}" "${_oi_ov_sha256}")
  endif()
endif()

set(_oi_ov_runtime_files)
foreach(item IN LISTS _oi_ov_libs)
  list(APPEND _oi_ov_runtime_files "${_oi_ov_root}/openvino/libs/${item}")
endforeach()
set(_oi_ov_license_paths)
foreach(item IN LISTS _oi_ov_license_files)
  list(APPEND _oi_ov_license_paths "${_oi_ov_root}/${_oi_ov_license_dir}/${item}")
endforeach()
list(APPEND _oi_ov_runtime_files ${_oi_ov_license_paths})
set(_oi_ov_missing)
foreach(file IN LISTS _oi_ov_runtime_files ITEMS "${_oi_ov_root}/openvino/include/openvino/c/openvino.h")
  if(NOT EXISTS "${file}")
    list(APPEND _oi_ov_missing "${file}")
  endif()
endforeach()
if(_oi_ov_missing)
  list(JOIN _oi_ov_missing "\n  " _oi_ov_missing_text)
  message(FATAL_ERROR "${_oi_ov_root} is not a complete OpenVINO ${OI_OPENVINO_VERSION} wheel, missing:\n"
                      "  ${_oi_ov_missing_text}")
endif()
message(STATUS "OpenVINO ${OI_OPENVINO_VERSION}: ${_oi_ov_root}")
set(OI_OPENVINO_RUNTIME_FILES "${_oi_ov_runtime_files}")

# cmake --install（cmake/OiInstall.cmake）：和编译目录一样放在插件旁边的 openvino/，许可证另放一份到
# licenses/openvino/。都属于组件 openvino。
if(OI_BUILD_PLUGINS)
  install(FILES ${OI_OPENVINO_RUNTIME_FILES}
          DESTINATION ${OI_INSTALL_PLUGIN_DIR}/openvino COMPONENT openvino)
  install(FILES ${_oi_ov_license_paths}
          DESTINATION ${OI_INSTALL_LICENSE_DIR}/openvino COMPONENT openvino)
endif()

add_library(oi_openvino_headers INTERFACE)
add_library(oi::openvino_headers ALIAS oi_openvino_headers)
target_include_directories(oi_openvino_headers SYSTEM INTERFACE "${_oi_ov_root}/openvino/include")
target_compile_definitions(oi_openvino_headers INTERFACE
  OI_OPENVINO_VERSION="${OI_OPENVINO_VERSION}"
  OI_OPENVINO_C_LIBRARY_NAME="${OI_OPENVINO_C_LIBRARY_NAME}")

function(oi_copy_openvino_runtime target)
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/openvino"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OI_OPENVINO_RUNTIME_FILES}
            "$<TARGET_FILE_DIR:${target}>/openvino"
    VERBATIM)
endfunction()

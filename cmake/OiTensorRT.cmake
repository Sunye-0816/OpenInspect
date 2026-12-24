# TensorRT for RTX 开发包：从 NVIDIA 官网下载，校验 SHA256，取出头文件给推理后端插件用。
# 只在 OI_WITH_TENSORRT=ON 时由根 CMakeLists.txt 引入；登记见 third_party/dependencies.json（tensorrt-rtx）。
#
# 开发包是 NVIDIA 的，免费但不开源（NVIDIA TensorRT RTX License）：不进仓库，不进安装包，CI 也不缓存、不上传，每次从官网下。
# 用 -DOI_WITH_TENSORRT=ON 编译就表示接受这份协议：
#   https://developer.download.nvidia.com/licenses/NVIDIA_TensorRT_RTX_License_(21Apr2025).pdf
# 它的头文件和开源的 TensorRT 不一样，不能换着用。
#
# 插件不链接运行库：用户自己下载官方的运行库，在界面里装，插件运行时按完整路径加载（见 plugins/infer_tensorrt/）。
# 不用装 CUDA：头文件只用到几个 CUDA 类型的声明，显卡驱动的接口由插件自己加载。
#
# 提供：
#   oi::tensorrt_headers    只有头文件的接口目标，按系统头文件引入（不受警告即错误影响）。
#   OI_TENSORRT_RUNTIME_DIR 开发包里的运行库所在的目录，只给测试用，不复制、不安装。
#
# 缓存变量：
#   OI_TENSORRT_DOWNLOAD_DIR  下载和解压的目录，默认 <构建目录>/_deps/tensorrt，几个构建目录可以共用。
#   OI_TENSORRT_ROOT          已经解压好的开发包（里面有 include/），离线编译用。设置后不下载，也不校验。

set(OI_TENSORRT_VERSION 1.8.2.18)

# 两个平台的开发包（CUDA 12.9 版）。NVIDIA 没有公布校验值，SHA256 是 2026-12-24 从官网下载以后算的。
# 升级版本时一起改 third_party/dependencies.json 和 apps/oi_station/acceleration.cpp 里运行库的校验值。
set(_oi_trt_site "https://developer.nvidia.com/downloads/trt/rtx_sdk/secure/1.8%20GA")
set(_oi_trt_file_win-x64 TensorRT-RTX-1.8.2.18-Windows-amd64-cuda-12.9-Release-external.zip)
set(_oi_trt_sha256_win-x64 f1e2ba67abad790869d185911f7984c2ec0b8722ead1214876a91fb0c69c9bba)
set(_oi_trt_libs_win-x64 bin/tensorrt_rtx_1_8.dll bin/tensorrt_onnxparser_rtx_1_8.dll)
set(_oi_trt_lib_patterns_win-x64 "*tensorrt_rtx_*.dll" "*tensorrt_onnxparser_rtx_*.dll")
set(_oi_trt_file_linux-x64 TensorRT-RTX-1.8.2.18-Linux-x86_64-cuda-12.9-Release-external.tar.zst)
set(_oi_trt_sha256_linux-x64 838815f3a6583846b17cb41ee011f3e0589f4c3f494f9c37d9a1e1234cd5cecb)
set(_oi_trt_libs_linux-x64 lib/libtensorrt_rtx.so.1 lib/libtensorrt_onnxparser_rtx.so.1)
set(_oi_trt_lib_patterns_linux-x64 "*/lib/libtensorrt_rtx.so*" "*/lib/libtensorrt_onnxparser_rtx.so*")

set(OI_TENSORRT_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/tensorrt" CACHE PATH
    "Directory where the TensorRT for RTX SDK is downloaded and extracted")
set(OI_TENSORRT_ROOT "" CACHE PATH
    "An already extracted TensorRT for RTX SDK (offline builds); skips download and SHA256 check")

set(_oi_trt_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  set(_oi_trt_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
endif()
string(TOLOWER "${_oi_trt_arch}" _oi_trt_arch)
set(_oi_trt_platform "")
if(_oi_trt_arch MATCHES "^(x64|amd64|x86_64)$")
  if(WIN32)
    set(_oi_trt_platform win-x64)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_oi_trt_platform linux-x64)
  endif()
endif()
if(NOT _oi_trt_platform)
  message(FATAL_ERROR
    "TensorRT for RTX ${OI_TENSORRT_VERSION} only exists for Windows x64 and Linux x86_64, not "
    "${CMAKE_SYSTEM_NAME} ${_oi_trt_arch}. Turn OI_WITH_TENSORRT off.")
endif()

if(OI_TENSORRT_ROOT)
  set(_oi_trt_root "${OI_TENSORRT_ROOT}")
else()
  set(_oi_trt_sha256 "${_oi_trt_sha256_${_oi_trt_platform}}")
  set(_oi_trt_archive "${OI_TENSORRT_DOWNLOAD_DIR}/${_oi_trt_file_${_oi_trt_platform}}")
  set(_oi_trt_url "${_oi_trt_site}/${_oi_trt_file_${_oi_trt_platform}}")
  set(_oi_trt_dir "${OI_TENSORRT_DOWNLOAD_DIR}/${OI_TENSORRT_VERSION}-${_oi_trt_platform}")
  set(_oi_trt_root "${_oi_trt_dir}/TensorRT-RTX-${OI_TENSORRT_VERSION}")

  # 解压完成后写一个标记文件，下次配置时直接用。
  set(_oi_trt_stamp "${_oi_trt_dir}/.oi-sha256")
  set(_oi_trt_stamp_value "")
  if(EXISTS "${_oi_trt_stamp}")
    file(READ "${_oi_trt_stamp}" _oi_trt_stamp_value)
  endif()
  if(NOT _oi_trt_stamp_value STREQUAL _oi_trt_sha256)
    # 已经下载过的也要重新校验，校验不过就重新下载。
    if(EXISTS "${_oi_trt_archive}")
      file(SHA256 "${_oi_trt_archive}" _oi_trt_actual)
      if(NOT _oi_trt_actual STREQUAL _oi_trt_sha256)
        file(REMOVE "${_oi_trt_archive}")
      endif()
    endif()
    if(NOT EXISTS "${_oi_trt_archive}")
      file(MAKE_DIRECTORY "${OI_TENSORRT_DOWNLOAD_DIR}")
      message(STATUS "Downloading the TensorRT for RTX ${OI_TENSORRT_VERSION} SDK: ${_oi_trt_url}")
      file(DOWNLOAD "${_oi_trt_url}" "${_oi_trt_archive}.part" TLS_VERIFY ON STATUS _oi_trt_status)
      list(GET _oi_trt_status 0 _oi_trt_code)
      if(NOT _oi_trt_code EQUAL 0)
        list(GET _oi_trt_status 1 _oi_trt_error)
        file(REMOVE "${_oi_trt_archive}.part")
        message(FATAL_ERROR "Failed to download ${_oi_trt_url}: ${_oi_trt_error}\n"
                            "For offline builds pass an extracted SDK as -DOI_TENSORRT_ROOT=<dir>.")
      endif()
      file(SHA256 "${_oi_trt_archive}.part" _oi_trt_actual)
      if(NOT _oi_trt_actual STREQUAL _oi_trt_sha256)
        file(REMOVE "${_oi_trt_archive}.part")
        message(FATAL_ERROR "SHA256 mismatch for ${_oi_trt_url}: expected ${_oi_trt_sha256}, "
                            "got ${_oi_trt_actual}")
      endif()
      file(RENAME "${_oi_trt_archive}.part" "${_oi_trt_archive}")
    endif()

    # 只取头文件和测试要用的运行库，不要示例程序和 Python 包。写了哪个模式就必须取到文件，所以两个平台分开写。
    file(REMOVE_RECURSE "${_oi_trt_dir}")
    file(ARCHIVE_EXTRACT INPUT "${_oi_trt_archive}" DESTINATION "${_oi_trt_dir}"
         PATTERNS "*/include/*" ${_oi_trt_lib_patterns_${_oi_trt_platform}})
    file(WRITE "${_oi_trt_stamp}" "${_oi_trt_sha256}")
  endif()
endif()

foreach(file IN ITEMS include/NvInfer.h include/NvInferRuntime.h include/NvOnnxParser.h
                      ${_oi_trt_libs_${_oi_trt_platform}})
  if(NOT EXISTS "${_oi_trt_root}/${file}")
    message(FATAL_ERROR "${_oi_trt_root} is not a TensorRT for RTX SDK, missing ${file}")
  endif()
endforeach()
list(GET _oi_trt_libs_${_oi_trt_platform} 0 _oi_trt_lib)
get_filename_component(OI_TENSORRT_RUNTIME_DIR "${_oi_trt_root}/${_oi_trt_lib}" DIRECTORY)
message(STATUS "TensorRT for RTX ${OI_TENSORRT_VERSION}: ${_oi_trt_root}")

add_library(oi_tensorrt_headers INTERFACE)
add_library(oi::tensorrt_headers ALIAS oi_tensorrt_headers)
target_include_directories(oi_tensorrt_headers SYSTEM INTERFACE "${_oi_trt_root}/include")

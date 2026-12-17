# ONNX Runtime 官方预编译包：下载、校验 SHA256、解压，提供给推理后端插件。
# 只在 OI_WITH_ONNXRUNTIME=ON 时由根 CMakeLists.txt 引入；登记见 third_party/dependencies.json。
#
# 插件不在链接时依赖 ONNX Runtime：先用 oi::setEnvironmentVariable 设置 ORT_DISABLE_TELEMETRY=1
# （官方包默认打开遥测），再用 oi::loadLibrary 按完整路径加载插件旁边 onnxruntime/ 目录里的动态库
# （见 oi/platform.h）。
#
# 提供：
#   oi::onnxruntime_headers
#       只有头文件的接口目标。头文件按系统头文件引入（不受警告即错误影响），并定义
#       ORT_API_MANUAL_INIT（C++ 接口不在静态初始化时调用 OrtGetApiBase，要先 Ort::InitApi(api)）、
#       OI_ONNXRUNTIME_VERSION（例如 "1.32.0"）和 OI_ONNXRUNTIME_LIBRARY_NAME（要加载的文件名）。
#   oi_copy_onnxruntime_runtime(<目标>)
#       构建 <目标> 之后，把动态库和 LICENSE、ThirdPartyNotices.txt、Privacy.md 复制到
#       <目标所在目录>/onnxruntime/。
#
# 缓存变量：
#   OI_ONNXRUNTIME_DOWNLOAD_DIR  下载和解压的目录，默认 <构建目录>/_deps/onnxruntime，几个构建目录可以共用。
#   OI_ONNXRUNTIME_ROOT          已经解压好的包目录（离线编译用）。设置后不下载，也不校验。

set(OI_ONNXRUNTIME_VERSION 1.32.0)

# 官方包的 SHA256（GitHub release v1.32.0）。升级版本时一起改，并更新 third_party/dependencies.json。
set(_oi_ort_sha256_win-x64 aaa1d04fcf86bd31e84b90bc0cbde80e632bd0720dcc5d8ba05c4fe45c09d127)
set(_oi_ort_sha256_osx-arm64 8ddca23f532b9d4fbb279ba9b08dab6c0ac94fdc9aec2eb44a1db7049216c043)
set(_oi_ort_sha256_linux-x64 bb169b7e374731730d2ae406fb39de7be4b315f413a9132efe896261c31bb503)
set(_oi_ort_sha256_linux-aarch64 81a46251dd90da4122f4b9ceb4433f836fbc79ee1eddffca7c09033af81a1939)

set(OI_ONNXRUNTIME_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/onnxruntime" CACHE PATH
    "Directory where the official ONNX Runtime package is downloaded and extracted")
set(OI_ONNXRUNTIME_ROOT "" CACHE PATH
    "An already extracted ONNX Runtime package (offline builds); skips download and SHA256 check")

# 目标平台对应的官方包。
set(_oi_ort_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  set(_oi_ort_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(_oi_ort_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
string(TOLOWER "${_oi_ort_arch}" _oi_ort_arch)
set(_oi_ort_platform "")
if(WIN32 AND _oi_ort_arch MATCHES "^(x64|amd64|x86_64)$")
  set(_oi_ort_platform win-x64)
elseif(APPLE AND _oi_ort_arch STREQUAL "arm64")
  set(_oi_ort_platform osx-arm64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_ort_arch MATCHES "^(x86_64|amd64)$")
  set(_oi_ort_platform linux-x64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_ort_arch MATCHES "^(aarch64|arm64)$")
  set(_oi_ort_platform linux-aarch64)
endif()

if(OI_ONNXRUNTIME_ROOT)
  set(_oi_ort_root "${OI_ONNXRUNTIME_ROOT}")
  if(EXISTS "${_oi_ort_root}/VERSION_NUMBER")
    file(READ "${_oi_ort_root}/VERSION_NUMBER" OI_ONNXRUNTIME_VERSION)
    string(STRIP "${OI_ONNXRUNTIME_VERSION}" OI_ONNXRUNTIME_VERSION)
  endif()
else()
  if(NOT _oi_ort_platform)
    message(FATAL_ERROR
      "ONNX Runtime ${OI_ONNXRUNTIME_VERSION} has no official package for "
      "${CMAKE_SYSTEM_NAME} ${_oi_ort_arch} (only Windows x64, macOS arm64, Linux x86_64 and "
      "aarch64). Turn OI_WITH_ONNXRUNTIME off, or point OI_ONNXRUNTIME_ROOT at an extracted package.")
  endif()
  set(_oi_ort_package onnxruntime-${_oi_ort_platform}-${OI_ONNXRUNTIME_VERSION})
  if(WIN32)
    set(_oi_ort_archive_name ${_oi_ort_package}.zip)
  else()
    set(_oi_ort_archive_name ${_oi_ort_package}.tgz)
  endif()
  set(_oi_ort_sha256 "${_oi_ort_sha256_${_oi_ort_platform}}")
  set(_oi_ort_archive "${OI_ONNXRUNTIME_DOWNLOAD_DIR}/${_oi_ort_archive_name}")
  set(_oi_ort_root "${OI_ONNXRUNTIME_DOWNLOAD_DIR}/${_oi_ort_package}")
endif()

# 运行时要加载的文件名。
if(WIN32)
  set(OI_ONNXRUNTIME_LIBRARY_NAME onnxruntime.dll)
elseif(APPLE)
  set(OI_ONNXRUNTIME_LIBRARY_NAME libonnxruntime.${OI_ONNXRUNTIME_VERSION}.dylib)
else()
  set(OI_ONNXRUNTIME_LIBRARY_NAME libonnxruntime.so.${OI_ONNXRUNTIME_VERSION})
endif()

if(NOT OI_ONNXRUNTIME_ROOT)
  # 解压完成后写一个标记文件，下次配置时直接用。
  set(_oi_ort_stamp "${_oi_ort_root}/.oi-sha256")
  set(_oi_ort_ready FALSE)
  if(EXISTS "${_oi_ort_stamp}")
    file(READ "${_oi_ort_stamp}" _oi_ort_stamp_value)
    if(_oi_ort_stamp_value STREQUAL _oi_ort_sha256)
      set(_oi_ort_ready TRUE)
    endif()
  endif()

  if(NOT _oi_ort_ready)
    # 已经下载过的压缩包也要重新校验，校验不过就重新下载。
    if(EXISTS "${_oi_ort_archive}")
      file(SHA256 "${_oi_ort_archive}" _oi_ort_actual)
      if(NOT _oi_ort_actual STREQUAL _oi_ort_sha256)
        file(REMOVE "${_oi_ort_archive}")
      endif()
    endif()
    if(NOT EXISTS "${_oi_ort_archive}")
      file(MAKE_DIRECTORY "${OI_ONNXRUNTIME_DOWNLOAD_DIR}")
      set(_oi_ort_url
        "https://github.com/microsoft/onnxruntime/releases/download/v${OI_ONNXRUNTIME_VERSION}/${_oi_ort_archive_name}")
      message(STATUS "Downloading ONNX Runtime ${OI_ONNXRUNTIME_VERSION}: ${_oi_ort_url}")
      file(DOWNLOAD "${_oi_ort_url}" "${_oi_ort_archive}.part" TLS_VERIFY ON STATUS _oi_ort_status)
      list(GET _oi_ort_status 0 _oi_ort_code)
      if(NOT _oi_ort_code EQUAL 0)
        list(GET _oi_ort_status 1 _oi_ort_error)
        file(REMOVE "${_oi_ort_archive}.part")
        message(FATAL_ERROR "Failed to download ${_oi_ort_url}: ${_oi_ort_error}\n"
                            "For offline builds pass an extracted package as -DOI_ONNXRUNTIME_ROOT=<dir>.")
      endif()
      file(SHA256 "${_oi_ort_archive}.part" _oi_ort_actual)
      if(NOT _oi_ort_actual STREQUAL _oi_ort_sha256)
        file(REMOVE "${_oi_ort_archive}.part")
        message(FATAL_ERROR "SHA256 mismatch for ${_oi_ort_archive_name}: expected "
                            "${_oi_ort_sha256}, got ${_oi_ort_actual}")
      endif()
      file(RENAME "${_oi_ort_archive}.part" "${_oi_ort_archive}")
    endif()

    # 只解压用得到的文件：Windows 包里有 460 MB 的 pdb，macOS 包里有调试符号。
    file(REMOVE_RECURSE "${_oi_ort_root}")
    set(_oi_ort_patterns)
    foreach(item include LICENSE ThirdPartyNotices.txt Privacy.md VERSION_NUMBER
                 lib/${OI_ONNXRUNTIME_LIBRARY_NAME})
      list(APPEND _oi_ort_patterns "${_oi_ort_package}/${item}")
    endforeach()
    file(ARCHIVE_EXTRACT INPUT "${_oi_ort_archive}" DESTINATION "${OI_ONNXRUNTIME_DOWNLOAD_DIR}"
         PATTERNS ${_oi_ort_patterns})
    file(WRITE "${_oi_ort_stamp}" "${_oi_ort_sha256}")
  endif()
endif()

set(_oi_ort_library "${_oi_ort_root}/lib/${OI_ONNXRUNTIME_LIBRARY_NAME}")
if(NOT EXISTS "${_oi_ort_root}/include/onnxruntime_c_api.h" OR NOT EXISTS "${_oi_ort_library}")
  message(FATAL_ERROR "${_oi_ort_root} is not a complete ONNX Runtime package: missing "
                      "include/onnxruntime_c_api.h or lib/${OI_ONNXRUNTIME_LIBRARY_NAME}")
endif()
message(STATUS "ONNX Runtime ${OI_ONNXRUNTIME_VERSION}: ${_oi_ort_root}")

set(_oi_ort_license_files)
foreach(item LICENSE ThirdPartyNotices.txt Privacy.md)
  if(EXISTS "${_oi_ort_root}/${item}")
    list(APPEND _oi_ort_license_files "${_oi_ort_root}/${item}")
  endif()
endforeach()
set(OI_ONNXRUNTIME_RUNTIME_FILES "${_oi_ort_library}" ${_oi_ort_license_files})

# cmake --install（cmake/OiInstall.cmake）：和编译目录一样放在插件旁边的 onnxruntime/，许可证另放一份到
# licenses/onnxruntime/。都属于组件 onnxruntime。
if(OI_BUILD_PLUGINS)
  install(FILES ${OI_ONNXRUNTIME_RUNTIME_FILES}
          DESTINATION ${OI_INSTALL_PLUGIN_DIR}/onnxruntime COMPONENT onnxruntime)
  install(FILES ${_oi_ort_license_files}
          DESTINATION ${OI_INSTALL_LICENSE_DIR}/onnxruntime COMPONENT onnxruntime)
endif()

add_library(oi_onnxruntime_headers INTERFACE)
add_library(oi::onnxruntime_headers ALIAS oi_onnxruntime_headers)
target_include_directories(oi_onnxruntime_headers SYSTEM INTERFACE "${_oi_ort_root}/include")
target_compile_definitions(oi_onnxruntime_headers INTERFACE
  ORT_API_MANUAL_INIT
  OI_ONNXRUNTIME_VERSION="${OI_ONNXRUNTIME_VERSION}"
  OI_ONNXRUNTIME_LIBRARY_NAME="${OI_ONNXRUNTIME_LIBRARY_NAME}")

function(oi_copy_onnxruntime_runtime target)
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${target}>/onnxruntime"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${OI_ONNXRUNTIME_RUNTIME_FILES}
            "$<TARGET_FILE_DIR:${target}>/onnxruntime"
    VERBATIM)
endfunction()

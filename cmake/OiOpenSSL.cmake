# OpenSSL：网页的 HTTPS、发给 MES 的 HTTPS 和 OPC UA 的加密用它（任务 039）。
# 只在 OI_WITH_OPENSSL=ON 时由根 CMakeLists.txt 引入；登记见 third_party/dependencies.json。
#
# OpenSSL 自己只发布源码，编它要 Perl 和 NASM，所以用 conda-forge 编好的包：从 conda.anaconda.org 下载、校验 SHA256，
# 取出头文件、动态库和许可证。用长期支持版 3.5（维护到 2030-04）。
#
# 提供：
#   oi::openssl               libssl 和 libcrypto（动态库）加头文件，头文件按系统头文件引入。
#   OI_OPENSSL_RUNTIME_FILES  要跟着程序走的两个动态库。
# 动态库放在程序旁边：Windows 上配置时就复制到编译目录的 bin/；macOS、Linux 上编译目录里的程序按 RPATH 找解压出来的，
# 装的时候（cmake --install）都装到 bin/。
#
# 缓存变量：
#   OI_OPENSSL_DOWNLOAD_DIR  下载和解压的目录，默认 <构建目录>/_deps/openssl，几个构建目录可以共用。
#   OI_OPENSSL_ROOT          已经解压好的包目录（离线编译用）：conda 包 pkg-*.tar.zst 和 info-*.tar.zst 解开后的样子。
#                            设置后不下载，也不校验。

set(OI_OPENSSL_VERSION 3.5.10)

# conda-forge 包的编号和 SHA256（2026-12-02 编的）。升级版本时一起改，并更新 third_party/dependencies.json。
set(_oi_ossl_build_win-64 hcddeb53_0)
set(_oi_ossl_sha256_win-64 9573f874b2873e225e42fff83afa3c37dadab6d4cdf7b511385dbcaef3248d61)
set(_oi_ossl_build_osx-arm64 hbc83236_0)
set(_oi_ossl_sha256_osx-arm64 f0505bc05209132b50f7256f3c8a379748fcbe5b0d22bf5c7b08825adca28322)
set(_oi_ossl_build_linux-64 h781a0a9_0)
set(_oi_ossl_sha256_linux-64 57e4df9df78560e0399ed0c43d13889f9f3196a7d34da00b804dd22477dbf735)
set(_oi_ossl_build_linux-aarch64 he6ad1d5_0)
set(_oi_ossl_sha256_linux-aarch64 3777c7dcf266009fb0fec6577aac04d6bda0fe1a69d6daed712815aae7ac4e02)

set(OI_OPENSSL_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/openssl" CACHE PATH
    "Directory where the OpenSSL package from conda-forge is downloaded and extracted")
set(OI_OPENSSL_ROOT "" CACHE PATH
    "An already extracted OpenSSL conda package (offline builds); skips download and SHA256 check")

set(_oi_ossl_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  set(_oi_ossl_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(_oi_ossl_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
string(TOLOWER "${_oi_ossl_arch}" _oi_ossl_arch)
set(_oi_ossl_platform "")
if(WIN32 AND _oi_ossl_arch MATCHES "^(x64|amd64|x86_64)$")
  set(_oi_ossl_platform win-64)
elseif(APPLE AND _oi_ossl_arch STREQUAL "arm64")
  set(_oi_ossl_platform osx-arm64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_ossl_arch MATCHES "^(x86_64|amd64)$")
  set(_oi_ossl_platform linux-64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_ossl_arch MATCHES "^(aarch64|arm64)$")
  set(_oi_ossl_platform linux-aarch64)
endif()

# 包里要用的文件。conda 的 Windows 包都放在 Library/ 下面。解压时每一条都必须找得到，所以分平台写。
set(_oi_ossl_files)
if(WIN32)
  set(_oi_ossl_include_path Library/include)
  set(_oi_ossl_ssl_path Library/bin/libssl-3-x64.dll)
  set(_oi_ossl_crypto_path Library/bin/libcrypto-3-x64.dll)
  list(APPEND _oi_ossl_files Library/lib/libssl.lib Library/lib/libcrypto.lib)
else()
  set(_oi_ossl_include_path include)
  if(APPLE)
    set(_oi_ossl_ssl_path lib/libssl.3.dylib)
    set(_oi_ossl_crypto_path lib/libcrypto.3.dylib)
  else()
    set(_oi_ossl_ssl_path lib/libssl.so.3)
    set(_oi_ossl_crypto_path lib/libcrypto.so.3)
  endif()
endif()
list(APPEND _oi_ossl_files "${_oi_ossl_include_path}/openssl/*" ${_oi_ossl_ssl_path}
     ${_oi_ossl_crypto_path})

if(OI_OPENSSL_ROOT)
  set(_oi_ossl_root "${OI_OPENSSL_ROOT}")
else()
  if(NOT _oi_ossl_platform)
    message(FATAL_ERROR
      "No OpenSSL package is registered for ${CMAKE_SYSTEM_NAME} ${_oi_ossl_arch} (only Windows x64, "
      "macOS arm64, Linux x86_64 and aarch64). Turn OI_WITH_OPENSSL off, or point OI_OPENSSL_ROOT at "
      "an extracted conda package.")
  endif()
  set(_oi_ossl_package
    "openssl-${OI_OPENSSL_VERSION}-${_oi_ossl_build_${_oi_ossl_platform}}")
  set(_oi_ossl_sha256 "${_oi_ossl_sha256_${_oi_ossl_platform}}")
  # 包名里没有平台，几个平台共用下载目录时（比如网络盘）要分开放。
  set(_oi_ossl_archive "${OI_OPENSSL_DOWNLOAD_DIR}/${_oi_ossl_platform}-${_oi_ossl_package}.conda")
  set(_oi_ossl_root "${OI_OPENSSL_DOWNLOAD_DIR}/${_oi_ossl_platform}-${_oi_ossl_package}")

  # 解压完成后写一个标记文件，下次配置时直接用。
  set(_oi_ossl_stamp "${_oi_ossl_root}/.oi-sha256")
  set(_oi_ossl_ready FALSE)
  if(EXISTS "${_oi_ossl_stamp}")
    file(READ "${_oi_ossl_stamp}" _oi_ossl_stamp_value)
    if(_oi_ossl_stamp_value STREQUAL _oi_ossl_sha256)
      set(_oi_ossl_ready TRUE)
    endif()
  endif()

  if(NOT _oi_ossl_ready)
    # 已经下载过的包也要重新校验，校验不过就重新下载。
    if(EXISTS "${_oi_ossl_archive}")
      file(SHA256 "${_oi_ossl_archive}" _oi_ossl_actual)
      if(NOT _oi_ossl_actual STREQUAL _oi_ossl_sha256)
        file(REMOVE "${_oi_ossl_archive}")
      endif()
    endif()
    if(NOT EXISTS "${_oi_ossl_archive}")
      file(MAKE_DIRECTORY "${OI_OPENSSL_DOWNLOAD_DIR}")
      set(_oi_ossl_url
        "https://conda.anaconda.org/conda-forge/${_oi_ossl_platform}/${_oi_ossl_package}.conda")
      message(STATUS "Downloading OpenSSL ${OI_OPENSSL_VERSION}: ${_oi_ossl_url}")
      file(DOWNLOAD "${_oi_ossl_url}" "${_oi_ossl_archive}.part" TLS_VERIFY ON STATUS _oi_ossl_status)
      list(GET _oi_ossl_status 0 _oi_ossl_code)
      if(NOT _oi_ossl_code EQUAL 0)
        list(GET _oi_ossl_status 1 _oi_ossl_error)
        file(REMOVE "${_oi_ossl_archive}.part")
        message(FATAL_ERROR "Failed to download ${_oi_ossl_url}: ${_oi_ossl_error}\n"
                            "For offline builds pass an extracted package as -DOI_OPENSSL_ROOT=<dir>.")
      endif()
      file(SHA256 "${_oi_ossl_archive}.part" _oi_ossl_actual)
      if(NOT _oi_ossl_actual STREQUAL _oi_ossl_sha256)
        file(REMOVE "${_oi_ossl_archive}.part")
        message(FATAL_ERROR "SHA256 mismatch for ${_oi_ossl_package}.conda: expected "
                            "${_oi_ossl_sha256}, got ${_oi_ossl_actual}")
      endif()
      file(RENAME "${_oi_ossl_archive}.part" "${_oi_ossl_archive}")
    endif()

    # .conda 是 zip，里面 pkg-*.tar.zst 是文件，info-*.tar.zst 是说明和许可证。只取用得到的：Windows 包里的
    # pdb 有几十 MB。
    file(REMOVE_RECURSE "${_oi_ossl_root}")
    file(ARCHIVE_EXTRACT INPUT "${_oi_ossl_archive}" DESTINATION "${_oi_ossl_root}")
    file(ARCHIVE_EXTRACT INPUT "${_oi_ossl_root}/pkg-${_oi_ossl_package}.tar.zst"
         DESTINATION "${_oi_ossl_root}" PATTERNS ${_oi_ossl_files})
    file(ARCHIVE_EXTRACT INPUT "${_oi_ossl_root}/info-${_oi_ossl_package}.tar.zst"
         DESTINATION "${_oi_ossl_root}" PATTERNS "info/licenses/*")
    file(GLOB _oi_ossl_parts "${_oi_ossl_root}/*.tar.zst")
    file(REMOVE ${_oi_ossl_parts})
    file(WRITE "${_oi_ossl_stamp}" "${_oi_ossl_sha256}")
  endif()
endif()

foreach(_oi_ossl_name include ssl crypto)
  set(_oi_ossl_${_oi_ossl_name} "${_oi_ossl_root}/${_oi_ossl_${_oi_ossl_name}_path}")
endforeach()
set(_oi_ossl_license "${_oi_ossl_root}/info/licenses/LICENSE.txt")
foreach(_oi_ossl_file IN ITEMS "${_oi_ossl_include}/openssl/ssl.h" "${_oi_ossl_ssl}"
        "${_oi_ossl_crypto}" "${_oi_ossl_license}")
  if(NOT EXISTS "${_oi_ossl_file}")
    message(FATAL_ERROR "${_oi_ossl_root} is not a complete OpenSSL package: missing ${_oi_ossl_file}")
  endif()
endforeach()
set(OI_OPENSSL_RUNTIME_FILES "${_oi_ossl_ssl}" "${_oi_ossl_crypto}")
message(STATUS "OpenSSL ${OI_OPENSSL_VERSION}: ${_oi_ossl_root}")

foreach(_oi_ossl_name ssl crypto)
  add_library(oi_openssl_${_oi_ossl_name} SHARED IMPORTED GLOBAL)
  set_target_properties(oi_openssl_${_oi_ossl_name} PROPERTIES
    IMPORTED_LOCATION "${_oi_ossl_${_oi_ossl_name}}")
  if(WIN32)
    set_target_properties(oi_openssl_${_oi_ossl_name} PROPERTIES
      IMPORTED_IMPLIB "${_oi_ossl_root}/Library/lib/lib${_oi_ossl_name}.lib")
  endif()
endforeach()
add_library(oi_openssl INTERFACE)
add_library(oi::openssl ALIAS oi_openssl)
target_include_directories(oi_openssl SYSTEM INTERFACE "${_oi_ossl_include}")
target_link_libraries(oi_openssl INTERFACE oi_openssl_ssl oi_openssl_crypto)

if(WIN32)
  file(COPY ${OI_OPENSSL_RUNTIME_FILES} DESTINATION "${CMAKE_BINARY_DIR}/bin")
endif()

# cmake --install（cmake/OiInstall.cmake）：oi_station 旁边，许可证放到 licenses/openssl/。
if(OI_BUILD_APPS)
  install(FILES ${OI_OPENSSL_RUNTIME_FILES} DESTINATION ${OI_INSTALL_BIN_DIR} COMPONENT core
          PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
  install(FILES "${_oi_ossl_license}" DESTINATION ${OI_INSTALL_LICENSE_DIR}/openssl COMPONENT core)
endif()

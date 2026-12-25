# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 跑 Python 算子的运行环境（任务 045）：CPython、numpy、OpenCV。只在 OI_WITH_PYTHON=ON 时由根 CMakeLists.txt 引入；
# 登记见 third_party/dependencies.json。不链接 Python，算子在单独的进程里跑（docs/adr/0002）。
#
# CPython 用 python-build-standalone 编好的包（GitHub 的发布页，SHA256 来自同一页的 SHA256SUMS），numpy 和
# opencv-python-headless 用 PyPI 的官方 wheel。版本和训练环境（python/oi_tools/training_packages.json）一样，但是另一份。
# 下载、校验 SHA256 后，在编译目录里拼成装好的样子，oi_cli、oi_station 从自己旁边找：
#   bin/python/runtime/python.exe                     Windows
#   bin/python/runtime/bin/python3                    macOS、Linux
#   bin/python/runtime/Lib/site-packages/             pip、numpy、cv2；macOS、Linux 上是 lib/python3.12/site-packages/
# 去掉的：图形界面库 Tcl/Tk 和用它的几个模块、Python 自己的测试、编译扩展用的头文件和导入库，以及 Windows 的 OpenCV 读视频
# 文件时才加载的 FFmpeg（LGPL）。
#
# cmake --install 的组件是 python。只有 Windows 上装：macOS、Linux 的 OpenCV wheel 直接链接 FFmpeg 等十来个库，去不掉，
# 许可证也没有逐个看过，所以只在编译目录里给开发和测试用，出这两个平台的发行版时再整理。
#
# 提供：
#   OI_PYTHON_EXECUTABLE  拼好的解释器。
#
# 缓存变量：
#   OI_PYTHON_DOWNLOAD_DIR  下载的目录，默认 <构建目录>/_deps/python，几个构建目录可以共用。离线编译时先把三个包按原名放进去，
#                           SHA256 对得上就不下载。

# 升级版本时，版本号、地址和 SHA256 一起改，对一遍新的包里多带了什么（third_party/cpython/NOTICE.md），并更新
# third_party/dependencies.json。
set(OI_PYTHON_VERSION 3.12.16)
set(_oi_py_release 20261215)
set(_oi_py_target_win-x64 x86_64-pc-windows-msvc)
set(_oi_py_sha256_win-x64 51ce1061f62891598a63d3adefd55d4e6381ac82f2d2dbc7fe352511789831da)
set(_oi_py_target_osx-arm64 aarch64-apple-darwin)
set(_oi_py_sha256_osx-arm64 608715a9847420a9928bdf8d2fb8138b85fdd688880a5f957c25513160597255)
set(_oi_py_target_linux-x64 x86_64-unknown-linux-gnu)
set(_oi_py_sha256_linux-x64 482ab7e324d42b0701f9ae88a8a86e9591b84a9a89d69e91d760796474609aad)
set(_oi_py_target_linux-aarch64 aarch64-unknown-linux-gnu)
set(_oi_py_sha256_linux-aarch64 377068f63325422b75679c9c1b3f9a73d5630ea545b289cfe4bc6b969dfd1c20)

set(_oi_py_pypi "https://files.pythonhosted.org/packages")
# numpy 2.5.5
set(_oi_py_numpy_win-x64
  "d1/71/b1ce51834c21020d189332979d38ba7350eb6cd7ca8c8ec424a663b0ca6f/numpy-2.5.5-cp312-cp312-win_amd64.whl"
  919eb420662b0b4ba34889df503f3d5329775b0c1d5f7e5f5af4fba8315b1e30)
set(_oi_py_numpy_osx-arm64
  "5c/f4/06db317e93dd6d618786004c1761214b113832bb77294c8513776956702a/numpy-2.5.5-cp312-cp312-macosx_11_0_arm64.whl"
  b96e9ee49ccbdb5676359f852a4497f7a9c5df6c377d8877f5330d6fd3ff42e4)
set(_oi_py_numpy_linux-x64
  "99/61/522b973ba38987b22a4a71beaed2ea6ac9fd4f687baaa2bc9a45100625e0/numpy-2.5.5-cp312-cp312-manylinux_2_27_x86_64.manylinux_2_28_x86_64.whl"
  704d819265e5d1064d932968e9ee85fff2103ccc78c05b878c06943ba27b8507)
set(_oi_py_numpy_linux-aarch64
  "c2/22/82184e9a5b50a4a298e9f8fe0bd8cfc483672dbfea8a3b57c78e2376b139/numpy-2.5.5-cp312-cp312-manylinux_2_27_aarch64.manylinux_2_28_aarch64.whl"
  a0750f2156d53446caca85663d0b65d67214e1664b9050454a731ea1418d176a)
# opencv-python-headless 5.1.0.95
set(_oi_py_opencv_win-x64
  "26/d1/a52c8d8e1cecf86725930170dfba1c7c1f59674ac8f131e96583aa41433d/opencv_python_headless-5.1.0.95-cp37-abi3-win_amd64.whl"
  2fd11ce2e88feb28869ad5762a31546ce0062e7c55c130c425ccd3918a19e4fa)
set(_oi_py_opencv_osx-arm64
  "a7/76/95bb6ecdb317bf839fc653d26055df7355b9290876ffebc0a8a68f0c8740/opencv_python_headless-5.1.0.95-cp37-abi3-macosx_15_0_arm64.whl"
  512f5c704eeedd0c550cf2daca42e4312f6d30bb047680f1563c661eb9ee7e82)
set(_oi_py_opencv_linux-x64
  "c2/be/cdf44e32b580af6c0e8f237665c538e6a5a37872f865e92e08fb854d5fd9/opencv_python_headless-5.1.0.95-cp37-abi3-manylinux_2_28_x86_64.whl"
  7d387d4a64abe0c737440d38b5a90822f9bbcc10c8ce06a35904d6ecf7a2fb30)
set(_oi_py_opencv_linux-aarch64
  "26/db/73313673e5c07eb4023c929022e6ef5f7cfd7885f7ea14019b1e1f74540a/opencv_python_headless-5.1.0.95-cp37-abi3-manylinux_2_28_aarch64.whl"
  11d9753e15b8b3c56e6aa765139f722ca19ff26016d43bc81035f5d122731a81)

set(OI_PYTHON_DOWNLOAD_DIR "${CMAKE_BINARY_DIR}/_deps/python" CACHE PATH
    "Directory where CPython and the numpy and OpenCV wheels are downloaded")

# 目标平台。
set(_oi_py_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  set(_oi_py_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(_oi_py_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
string(TOLOWER "${_oi_py_arch}" _oi_py_arch)
if(WIN32 AND _oi_py_arch MATCHES "^(x64|amd64|x86_64)$")
  set(_oi_py_platform win-x64)
elseif(APPLE AND _oi_py_arch STREQUAL "arm64")
  set(_oi_py_platform osx-arm64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_py_arch MATCHES "^(x86_64|amd64)$")
  set(_oi_py_platform linux-x64)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _oi_py_arch MATCHES "^(aarch64|arm64)$")
  set(_oi_py_platform linux-aarch64)
else()
  message(FATAL_ERROR "The Python runtime is only set up for Windows x64, macOS arm64, Linux x86_64 and aarch64, "
                      "not ${CMAKE_SYSTEM_NAME} ${_oi_py_arch}. Turn OI_WITH_PYTHON off.")
endif()

# 下载一个文件并校验。已经下载过的也要重新校验，校验不过就重新下载。网络断了再试两次。
function(_oi_py_fetch url sha256 path)
  if(EXISTS "${path}")
    file(SHA256 "${path}" actual)
    if(actual STREQUAL sha256)
      return()
    endif()
    file(REMOVE "${path}")
  endif()
  file(MAKE_DIRECTORY "${OI_PYTHON_DOWNLOAD_DIR}")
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

set(_oi_py_root "${CMAKE_BINARY_DIR}/bin/python/runtime")
if(WIN32)
  set(OI_PYTHON_EXECUTABLE "${_oi_py_root}/python.exe")
  set(_oi_py_lib "${_oi_py_root}/Lib")
  set(_oi_py_license "${_oi_py_root}/LICENSE.txt")
else()
  set(OI_PYTHON_EXECUTABLE "${_oi_py_root}/bin/python3")
  set(_oi_py_lib "${_oi_py_root}/lib/python3.12")
  set(_oi_py_license "${_oi_py_lib}/LICENSE.txt")
endif()

# 拼好后写一个标记文件，本文件没改过，下次配置时就直接用。
set(_oi_py_stamp "${CMAKE_BINARY_DIR}/_deps/python-runtime.stamp")
file(SHA256 "${CMAKE_CURRENT_LIST_FILE}" _oi_py_wanted)
set(_oi_py_ready "")
if(EXISTS "${_oi_py_stamp}" AND EXISTS "${OI_PYTHON_EXECUTABLE}")
  file(READ "${_oi_py_stamp}" _oi_py_ready)
endif()
if(NOT _oi_py_ready STREQUAL _oi_py_wanted)
  set(_oi_py_target "${_oi_py_target_${_oi_py_platform}}")
  set(_oi_py_archive "cpython-${OI_PYTHON_VERSION}+${_oi_py_release}-${_oi_py_target}-install_only_stripped.tar.gz")
  string(REPLACE "+" "%2B" _oi_py_url "${_oi_py_archive}")
  _oi_py_fetch(
    "https://github.com/astral-sh/python-build-standalone/releases/download/${_oi_py_release}/${_oi_py_url}"
    ${_oi_py_sha256_${_oi_py_platform}} "${OI_PYTHON_DOWNLOAD_DIR}/${_oi_py_archive}")
  message(STATUS "Unpacking the Python runtime into ${_oi_py_root}")
  # 包里最外层的目录叫 python。
  set(_oi_py_unpack "${CMAKE_BINARY_DIR}/_deps/python-unpack")
  file(REMOVE_RECURSE "${_oi_py_unpack}" "${_oi_py_root}")
  file(ARCHIVE_EXTRACT INPUT "${OI_PYTHON_DOWNLOAD_DIR}/${_oi_py_archive}" DESTINATION "${_oi_py_unpack}")
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/bin/python")
  file(RENAME "${_oi_py_unpack}/python" "${_oi_py_root}")
  file(REMOVE_RECURSE "${_oi_py_unpack}")

  foreach(_oi_py_package numpy opencv)
    list(GET _oi_py_${_oi_py_package}_${_oi_py_platform} 0 _oi_py_url)
    list(GET _oi_py_${_oi_py_package}_${_oi_py_platform} 1 _oi_py_sha256)
    get_filename_component(_oi_py_wheel "${_oi_py_url}" NAME)
    _oi_py_fetch("${_oi_py_pypi}/${_oi_py_url}" ${_oi_py_sha256} "${OI_PYTHON_DOWNLOAD_DIR}/${_oi_py_wheel}")
    file(ARCHIVE_EXTRACT INPUT "${OI_PYTHON_DOWNLOAD_DIR}/${_oi_py_wheel}" DESTINATION "${_oi_py_lib}/site-packages")
  endforeach()

  # 要去掉的。ensurepip 里是又一份 pip，site-packages 里已经有了。
  set(_oi_py_drop
    "${_oi_py_lib}/ensurepip" "${_oi_py_lib}/idlelib" "${_oi_py_lib}/test" "${_oi_py_lib}/tkinter"
    "${_oi_py_lib}/turtledemo" "${_oi_py_lib}/turtle.py" "${_oi_py_root}/include")
  if(WIN32)
    file(GLOB _oi_py_globbed
      "${_oi_py_root}/DLLs/_test*.pyd" "${_oi_py_root}/DLLs/_ctypes_test.pyd" "${_oi_py_root}/DLLs/_tkinter.pyd"
      "${_oi_py_root}/DLLs/tcl*.dll" "${_oi_py_root}/DLLs/tk*.dll"
      "${_oi_py_lib}/site-packages/cv2/opencv_videoio_ffmpeg*.dll")
    list(APPEND _oi_py_drop "${_oi_py_root}/Scripts" "${_oi_py_root}/libs" "${_oi_py_root}/tcl")
  else()
    file(GLOB _oi_py_globbed
      "${_oi_py_lib}/lib-dynload/_test*" "${_oi_py_lib}/lib-dynload/_ctypes_test*"
      "${_oi_py_lib}/lib-dynload/_tkinter*" "${_oi_py_lib}/config-*" "${_oi_py_root}/lib/itcl*"
      "${_oi_py_root}/lib/libtcl*" "${_oi_py_root}/lib/libtk*" "${_oi_py_root}/lib/tcl*" "${_oi_py_root}/lib/tk*"
      "${_oi_py_root}/lib/thread*" "${_oi_py_root}/bin/idle3*")
    list(APPEND _oi_py_drop "${_oi_py_root}/share" "${_oi_py_root}/lib/pkgconfig")
  endif()
  file(REMOVE_RECURSE ${_oi_py_drop} ${_oi_py_globbed})

  # 先编译成 .pyc：装好以后跑脚本的低权限账号写不了程序目录，没有的话每次起进程都要重新编译。用 unchecked-hash，
  # 拷贝、打包改了文件时间也照样认。
  execute_process(
    COMMAND "${OI_PYTHON_EXECUTABLE}" -I -m compileall -q -j 0 --invalidation-mode unchecked-hash "${_oi_py_lib}"
    OUTPUT_VARIABLE _oi_py_output ERROR_VARIABLE _oi_py_output RESULT_VARIABLE _oi_py_code)
  if(NOT _oi_py_code EQUAL 0)
    message(FATAL_ERROR "Cannot compile the Python runtime (${_oi_py_code}):\n${_oi_py_output}")
  endif()
  # 三个包都能用，版本也对。
  execute_process(
    COMMAND "${OI_PYTHON_EXECUTABLE}" -I -c
      "import sys, numpy, cv2; print('.'.join(map(str, sys.version_info[:3])), numpy.__version__, cv2.__version__)"
    OUTPUT_VARIABLE _oi_py_output ERROR_VARIABLE _oi_py_error RESULT_VARIABLE _oi_py_code
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT _oi_py_code EQUAL 0 OR NOT _oi_py_output STREQUAL "${OI_PYTHON_VERSION} 2.5.5 5.1.0")
    message(FATAL_ERROR "The Python runtime does not work (${_oi_py_code}): ${_oi_py_output}\n${_oi_py_error}")
  endif()
  file(WRITE "${_oi_py_stamp}" "${_oi_py_wanted}")
endif()
message(STATUS "Python runtime: CPython ${OI_PYTHON_VERSION}, numpy 2.5.5, opencv-python-headless 5.1.0.95")

if(WIN32 AND OI_BUILD_APPS)
  install(DIRECTORY "${_oi_py_root}" DESTINATION ${OI_INSTALL_BIN_DIR}/python COMPONENT python
          USE_SOURCE_PERMISSIONS)
  # 许可证：Python 自己的，和两个 wheel 里带的。包里漏掉的在 third_party/cpython/、
  # third_party/opencv-python-headless/，由 oi_install_project_files 装到同一个目录。
  install(FILES "${_oi_py_license}" DESTINATION ${OI_INSTALL_LICENSE_DIR}/cpython COMPONENT python)
  install(DIRECTORY "${_oi_py_lib}/site-packages/numpy-2.5.5.dist-info/licenses/"
          DESTINATION ${OI_INSTALL_LICENSE_DIR}/numpy COMPONENT python)
  install(FILES "${_oi_py_lib}/site-packages/cv2/LICENSE.txt" "${_oi_py_lib}/site-packages/cv2/LICENSE-3RD-PARTY.txt"
          DESTINATION ${OI_INSTALL_LICENSE_DIR}/opencv-python-headless COMPONENT python)
endif()

# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
#
# 安装规则（任务 025）。根 CMakeLists.txt 在建任何目标之前包含本文件。
#
#   cmake --install <编译目录> --prefix <目录> [--config Release] [--component <组件>]
#
# 装出来的目录和编译目录里的 bin/ 一个样子，程序按编译目录里的样子找插件和 DLL：
#   bin/              oi_cli、oi_station、oi_core；OI_WITH_OPENSSL=ON 时还有 OpenSSL 的两个动态库；Windows 上还有它们要用的
#                     vcpkg 的 DLL
#   bin/plugins/      插件（oi_add_plugin）；Windows 上还有插件要用的 vcpkg 的 DLL；推理运行库在 onnxruntime/、openvino/，
#                     文字识别的模型在 ocr_models/（OI_WITH_OCR_MODELS=ON 时）
#   bin/python/       Python 算子：脚本用的 openinspect 包；Windows 上 OI_WITH_PYTHON=ON 时还有运行环境 runtime/
#   ui/               界面（OI_INSTALL_UI_DIR，默认 ui/dist，先在 ui/ 里 npm run build；没有时不装）
#   training/         训练工具和 uv，给 oi_station --training-tools（OI_WITH_TRAINING_TOOLS=ON 时）
#   licenses/         OpenInspect 的 LICENSE、NOTICE，带进去的第三方组件的许可证全文，每个组件一个子目录
# 测试程序、bin/test_plugins/ 和 Windows 的导入库（.lib，组件 devel，默认不装）不装。
#
# 组件（安装包按组件取文件）：
#   core          核心、两个程序、不属于下面几项的插件、界面、许可证
#   camera        相机驱动插件 acquire.aravis、acquire.gentl，以及它们要用的 Aravis、GLib 等 DLL
#   onnxruntime   infer.onnxruntime 插件和 ONNX Runtime（cmake/OiOnnxRuntime.cmake）
#   openvino      infer.openvino 插件和 OpenVINO（cmake/OiOpenVINO.cmake）
#   tensorrt      infer.tensorrt 插件，不带 NVIDIA 的运行库（cmake/OiTensorRT.cmake）
#   training      训练工具和 uv（cmake/OiTrainingTools.cmake），只装在训练电脑上
#   ocr           文字识别的模型（cmake/OiOcrModels.cmake）
#   python        Python 算子的 openinspect 包（apps/python_host）和运行环境（cmake/OiPythonRuntime.cmake）
#
# Windows：vcpkg 的 DLL 由 vcpkg 的 x_vcpkg_install_local_dependencies 按依赖找齐，装在用它的程序或插件旁边，
# 和编译时 vcpkg 复制到编译目录里的一样。插件按完整路径加载（LOAD_WITH_ALTERED_SEARCH_PATH），先在插件自己的
# 目录里找它要的 DLL，不找 bin/，所以 bin/plugins/ 里也要有一份。VC++ 运行库不装，由安装程序带微软的
# vc_redist.x64.exe（third_party/dependencies.json）。
#
# macOS、Linux：RPATH 改成相对位置（@loader_path、$ORIGIN），bin/ 整个挪走也能用。用 vcpkg 编成动态库的
# Aravis、GLib 还留在编译目录的 vcpkg_installed 里，装好的相机插件按绝对路径找它们（plugins/acquire_aravis、plugins/acquire_gentl）；
# 出 macOS、Linux 的发行版时再把它们带上。

set(OI_INSTALL_BIN_DIR bin)
set(OI_INSTALL_PLUGIN_DIR bin/plugins)
set(OI_INSTALL_LICENSE_DIR licenses)
set(OI_INSTALL_UI_DIR "${PROJECT_SOURCE_DIR}/ui/dist" CACHE PATH
  "Built UI files (npm run build in ui/) that cmake --install copies to ui/; skipped when missing")

if(APPLE)
  set(OI_RPATH_ORIGIN "@loader_path")
else()
  set(OI_RPATH_ORIGIN "$ORIGIN")
endif()
if(NOT WIN32)
  # 程序和 oi_core 在同一个目录；插件另加 ..（oi_add_plugin）。
  set(CMAKE_INSTALL_RPATH "${OI_RPATH_ORIGIN}")
endif()

# oi_install_binary(<target> <目录> <组件>)
# 装一个程序、动态库或插件；Windows 上用 vcpkg 编时，连同它要用的 vcpkg 的 DLL 一起装到同一个目录。
function(oi_install_binary target destination component)
  install(TARGETS ${target}
    RUNTIME DESTINATION ${destination} COMPONENT ${component}
    LIBRARY DESTINATION ${destination} COMPONENT ${component}
    ARCHIVE DESTINATION lib COMPONENT devel EXCLUDE_FROM_ALL)
  if(COMMAND x_vcpkg_install_local_dependencies)
    # 只在 Windows 上起作用。
    x_vcpkg_install_local_dependencies(TARGETS ${target} DESTINATION ${destination}
                                       COMPONENT ${component})
  endif()
endfunction()

# oi_install_project_files()
# 根 CMakeLists.txt 在最后调用：OpenInspect 自己的许可证、带源码编译的第三方代码和 vcpkg 的库的许可证、界面。
function(oi_install_project_files)
  install(FILES "${PROJECT_SOURCE_DIR}/LICENSE" "${PROJECT_SOURCE_DIR}/NOTICE"
          DESTINATION ${OI_INSTALL_LICENSE_DIR}/OpenInspect COMPONENT core)

  # third_party/ 下每个带源码的组件：LICENSE、LICENCE、COPYING、NOTICE 开头的文件和 LICENSES 目录。
  # 只有某些预设才编译的（例如 shape_based_matching 要 OpenCV）也照样装，多带一份许可证没有坏处。
  file(GLOB vendored LIST_DIRECTORIES true "${PROJECT_SOURCE_DIR}/third_party/*")
  foreach(dir IN LISTS vendored)
    if(NOT IS_DIRECTORY "${dir}")
      continue()
    endif()
    get_filename_component(name "${dir}" NAME)
    file(GLOB texts LIST_DIRECTORIES false
      "${dir}/LICENSE*" "${dir}/LICENCE*" "${dir}/COPYING*" "${dir}/NOTICE*")
    if(texts)
      install(FILES ${texts} DESTINATION ${OI_INSTALL_LICENSE_DIR}/${name} COMPONENT core)
    endif()
    if(IS_DIRECTORY "${dir}/LICENSES")
      install(DIRECTORY "${dir}/LICENSES" DESTINATION ${OI_INSTALL_LICENSE_DIR}/${name} COMPONENT core)
    endif()
  endforeach()

  # vcpkg 装的包：third_party/dependencies.json 里登记为随程序带的（kind 为 cpp，use 为 link-static 或
  # link-dynamic）才装它的 share/<包>/copyright，例如 OpenCV 和它带的 libpng、libjpeg-turbo、zlib，Aravis、GLib 等。
  # 只在编译机上用的包不装：pkgconf、GLib 编译时要的 gettext 命令行工具（GPL）、vcpkg-cmake 这类辅助包。
  # Windows 上它们和要带的包装在同一个 vcpkg_installed/<三元组>/ 里，所以不能按目录全收。
  if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
    set(registry "${PROJECT_SOURCE_DIR}/third_party/dependencies.json")
    set_property(DIRECTORY "${PROJECT_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${registry}")
    file(READ "${registry}" deps)
    string(JSON count LENGTH "${deps}" dependencies)
    math(EXPR last "${count} - 1")
    foreach(i RANGE ${last})
      string(JSON port GET "${deps}" dependencies ${i} name)
      string(JSON kind GET "${deps}" dependencies ${i} kind)
      string(JSON use GET "${deps}" dependencies ${i} use)
      set(copyright "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/${port}/copyright")
      if(kind STREQUAL "cpp" AND use MATCHES "^link-(static|dynamic)$" AND EXISTS "${copyright}")
        install(FILES "${copyright}" DESTINATION ${OI_INSTALL_LICENSE_DIR}/vcpkg/${port} COMPONENT core)
      endif()
    endforeach()
  endif()

  # 界面：没编译过时跳过。Vite 汇总的界面里各 npm 包的许可证（licenses.txt）另放一份到 licenses/ui/；
  # install(FILES ... OPTIONAL) 在文件不在时也会建出空目录，所以这里自己判断。
  install(DIRECTORY "${OI_INSTALL_UI_DIR}/" DESTINATION ui COMPONENT core OPTIONAL)
  install(CODE "
    if(EXISTS \"${OI_INSTALL_UI_DIR}/licenses.txt\")
      file(INSTALL \"${OI_INSTALL_UI_DIR}/licenses.txt\"
           DESTINATION \"\${CMAKE_INSTALL_PREFIX}/${OI_INSTALL_LICENSE_DIR}/ui\")
    endif()" COMPONENT core)
endfunction()

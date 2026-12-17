# oi_add_third_party_library(<name> SOURCES <files...>
#                            [INCLUDE_DIRS <dirs...>] [LIBS <targets...>] [DEFINITIONS <defs...>])
#
# 把放在 third_party/<名称>/ 下、需要随源码一起编译的第三方代码编译成静态库 <name>，供插件链接。
# 第三方代码不按本项目的警告标准编译（也不为了消警告去改它的源码）：
#   - 去掉根 CMakeLists.txt 加的 /W4 /WX /permissive- 和 -Wall -Wextra -Wpedantic -Werror，并关闭警告；
#   - INCLUDE_DIRS 作为系统头文件目录导出，插件包含这些头文件时也不会因为警告即错误而失败；
#   - 保留 MSVC 的 /utf-8（第三方源码里常有中文注释）；
#   - 位置无关代码、符号默认隐藏（C++ 和 C 都是），链接进插件后不会从插件导出。
# 不要在这里加 -march=native、-fopenmp 这类与机器或编译器绑定的选项。
function(oi_add_third_party_library name)
  cmake_parse_arguments(ARG "" "" "SOURCES;INCLUDE_DIRS;LIBS;DEFINITIONS" ${ARGN})
  add_library(${name} STATIC ${ARG_SOURCES})

  get_target_property(opts ${name} COMPILE_OPTIONS)
  if(opts)
    list(REMOVE_ITEM opts /W4 /WX /permissive- -Wall -Wextra -Wpedantic -Werror)
    set_property(TARGET ${name} PROPERTY COMPILE_OPTIONS "${opts}")
  endif()
  if(MSVC)
    target_compile_options(${name} PRIVATE /W0)
  else()
    target_compile_options(${name} PRIVATE -w)
  endif()

  if(ARG_INCLUDE_DIRS)
    target_include_directories(${name} SYSTEM PUBLIC ${ARG_INCLUDE_DIRS})
  endif()
  if(ARG_LIBS)
    target_link_libraries(${name} PUBLIC ${ARG_LIBS})
  endif()
  if(ARG_DEFINITIONS)
    target_compile_definitions(${name} PUBLIC ${ARG_DEFINITIONS})
  endif()
  set_target_properties(${name} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
endfunction()

# ZXing-C++（third_party/zxing-cpp/NOTICE.md）：只有读码的部分。库本身要用 C++20 编译，头文件是 C++17，
# 所以只有这个第三方库按 C++20 编。
set(oi_zxing_dir ${PROJECT_SOURCE_DIR}/third_party/zxing-cpp)
file(GLOB_RECURSE oi_zxing_sources CONFIGURE_DEPENDS
  ${oi_zxing_dir}/src/*.cpp ${oi_zxing_dir}/src/*.c)
oi_add_third_party_library(oi_zxing
  SOURCES ${oi_zxing_sources}
  INCLUDE_DIRS ${oi_zxing_dir}/src ${oi_zxing_dir}/generated)
set_target_properties(oi_zxing PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
target_compile_definitions(oi_zxing PRIVATE ZXING_INTERNAL)
if(MSVC)
  target_compile_definitions(oi_zxing PRIVATE
    NOMINMAX _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS _SCL_SECURE_NO_WARNINGS)
else()
  # 不优化时慢十几倍，Debug 编译也开着，测试才跑得动。
  target_compile_options(oi_zxing PRIVATE $<$<CONFIG:Debug>:-O2>)
endif()

# 读码的算法单独编成静态库，测试直接链接它。
add_library(oi_code_reader STATIC code_reader.cpp ean_check.cpp stripes.cpp)
target_include_directories(oi_code_reader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(oi_code_reader PUBLIC opencv_core PRIVATE opencv_imgproc oi_zxing)
set_target_properties(oi_code_reader PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

# read.code、read.code_fixtured（任务 036）。
oi_add_plugin(read_code
  SOURCES read_code_op.cpp
  LIBS oi_code_reader oi::text_region)

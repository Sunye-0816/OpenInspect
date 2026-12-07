# 亚像素形状匹配插件（locate.shape_match）。
# 第三方源码 shape_based_matching（含 MIPP 和 CPU 版 cuda_icp）编译成静态库供插件链接，
# 不加 -march=native / -mfpu=neon / -fopenmp，也不开启 CUDA。
set(OI_SBM_DIR "${CMAKE_SOURCE_DIR}/third_party/shape_based_matching")

oi_add_third_party_library(oi_shape_based_matching_tp
  SOURCES
    "${OI_SBM_DIR}/line2Dup.cpp"
    "${OI_SBM_DIR}/cuda_icp/icp.cpp"
    "${OI_SBM_DIR}/cuda_icp/scene/common.cpp"
    "${OI_SBM_DIR}/cuda_icp/scene/edge_scene/edge_scene.cpp"
  INCLUDE_DIRS
    "${OI_SBM_DIR}"
    "${OI_SBM_DIR}/MIPP"
  LIBS
    oi::eigen
    opencv_core
    opencv_imgproc)

oi_add_plugin(locate_shape_match
  SOURCES
    shape_match_op.cpp
  LIBS
    oi::cv_bridge
    oi_shape_based_matching_tp
    opencv_imgproc
    opencv_imgcodecs)

# 插件共用的代码（不是插件）。oi::cv_bridge：oi::Image 与 cv::Mat 零拷贝互转，只有头文件。
add_library(oi_cv_bridge INTERFACE)
add_library(oi::cv_bridge ALIAS oi_cv_bridge)
target_include_directories(oi_cv_bridge INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(oi_cv_bridge INTERFACE oi::core opencv_core)

# oi::cv_imgio：按 UTF-8 路径读写图片文件（oi/cv_imgio.h），支持中文路径。只有头文件。
add_library(oi_cv_imgio INTERFACE)
add_library(oi::cv_imgio ALIAS oi_cv_imgio)
target_link_libraries(oi_cv_imgio INTERFACE oi::cv_bridge opencv_imgcodecs)

# oi::eigen：Eigen（MPL-2.0，只有头文件）。统一定义 EIGEN_MPL2_ONLY，保证不会用到 Eigen 里非 MPL-2.0 的代码。
# 插件和第三方代码需要 Eigen 时都链接这个目标，不要直接链接 Eigen3::Eigen。
add_library(oi_eigen INTERFACE)
add_library(oi::eigen ALIAS oi_eigen)
target_link_libraries(oi_eigen INTERFACE Eigen3::Eigen)
target_compile_definitions(oi_eigen INTERFACE EIGEN_MPL2_ONLY)

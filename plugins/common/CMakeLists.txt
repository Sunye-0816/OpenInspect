# 插件共用的代码（不是插件）。oi::cv_bridge：oi::Image 与 cv::Mat 零拷贝互转，只有头文件。
add_library(oi_cv_bridge INTERFACE)
add_library(oi::cv_bridge ALIAS oi_cv_bridge)
target_include_directories(oi_cv_bridge INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(oi_cv_bridge INTERFACE oi::core opencv_core)

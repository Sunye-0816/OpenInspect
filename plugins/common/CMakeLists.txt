# 插件共用的代码（不是插件）。

# oi::geom_fit：稳健拟合直线和圆（oi/geom_fit.h），只用标准 C++，不依赖 OpenCV，总是编译。
# 静态库，位置无关、符号默认隐藏，链接进插件后不会从插件导出。
add_library(oi_geom_fit STATIC src/geom_fit.cpp)
add_library(oi::geom_fit ALIAS oi_geom_fit)
target_include_directories(oi_geom_fit PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(oi_geom_fit PUBLIC oi::core)
set_target_properties(oi_geom_fit PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

# oi::modbus_tcp：Modbus TCP 客户端（oi/modbus_tcp.h），只依赖核心，总是编译。
add_library(oi_modbus_tcp STATIC src/modbus_tcp.cpp)
add_library(oi::modbus_tcp ALIAS oi_modbus_tcp)
target_include_directories(oi_modbus_tcp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(oi_modbus_tcp PUBLIC oi::core)
set_target_properties(oi_modbus_tcp PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

# oi::ocr_font_file：读写字模文件（oi/ocr_font_file.h），read.ocr_font 和 oi_station 共用，不依赖 OpenCV，总是编译。
# 里面用 nlohmann/json（MIT、CC0-1.0），用到它的插件要在许可证里写上。
add_library(oi_ocr_font_file STATIC src/ocr_font_file.cpp)
add_library(oi::ocr_font_file ALIAS oi_ocr_font_file)
target_include_directories(oi_ocr_font_file PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(oi_ocr_font_file SYSTEM PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/nlohmann_json)
target_link_libraries(oi_ocr_font_file PUBLIC oi::core)
set_target_properties(oi_ocr_font_file PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)

# 下面的目标依赖 OpenCV 或 Eigen，只在 OI_WITH_OPENCV=ON 时编译。
if(OI_WITH_OPENCV)
  # oi::cv_bridge：oi::Image 与 cv::Mat 零拷贝互转，只有头文件。
  add_library(oi_cv_bridge INTERFACE)
  add_library(oi::cv_bridge ALIAS oi_cv_bridge)
  target_include_directories(oi_cv_bridge INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(oi_cv_bridge INTERFACE oi::core opencv_core)

  # oi::cv_imgio：按 UTF-8 路径读写图片文件（oi/cv_imgio.h），支持中文路径。只有头文件。
  add_library(oi_cv_imgio INTERFACE)
  add_library(oi::cv_imgio ALIAS oi_cv_imgio)
  target_link_libraries(oi_cv_imgio INTERFACE oi::cv_bridge opencv_imgcodecs)

  # oi::text_region：读码、读文字共用的搜索区域和结果排序（oi/text_region.h）、读参数（oi/op_params.h）。只有头文件。
  add_library(oi_text_region INTERFACE)
  add_library(oi::text_region ALIAS oi_text_region)
  target_link_libraries(oi_text_region INTERFACE oi::cv_bridge opencv_imgproc)

  # oi::edge_core：卡尺一维边缘提取（矩形与圆弧采样，oi/edge_core.h），依赖 OpenCV。
  # 静态库，位置无关、符号默认隐藏，链接进插件后不会从插件导出。
  add_library(oi_edge_core STATIC src/edge_core.cpp)
  add_library(oi::edge_core ALIAS oi_edge_core)
  target_include_directories(oi_edge_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(oi_edge_core PUBLIC oi::cv_bridge opencv_imgproc)
  set_target_properties(oi_edge_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  # oi::model_input：按 model.json 约定把 oi::Image 预处理成 NCHW FP32 模型输入张量（oi/model_input.h），依赖 OpenCV。
  # 静态库，位置无关、符号默认隐藏，链接进插件后不会从插件导出。
  add_library(oi_model_input STATIC src/model_input.cpp)
  add_library(oi::model_input ALIAS oi_model_input)
  target_include_directories(oi_model_input PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(oi_model_input PUBLIC oi::cv_bridge opencv_imgproc)
  set_target_properties(oi_model_input PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  # oi::camera_pixels：相机的像素格式转成 oi::Image、反复使用图像内存（oi/camera_pixels.h），相机驱动插件共用。
  # 不依赖 Aravis；OpenCV 只用于 Bayer 去马赛克。
  add_library(oi_camera_pixels STATIC src/camera_pixels.cpp)
  add_library(oi::camera_pixels ALIAS oi_camera_pixels)
  target_include_directories(oi_camera_pixels PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(oi_camera_pixels PUBLIC oi::cv_bridge opencv_imgproc)
  set_target_properties(oi_camera_pixels PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  # oi::eigen：Eigen（MPL-2.0，只有头文件）。统一定义 EIGEN_MPL2_ONLY，保证不会用到 Eigen 里非 MPL-2.0 的代码。
  # 插件和第三方代码需要 Eigen 时都链接这个目标，不要直接链接 Eigen3::Eigen。
  add_library(oi_eigen INTERFACE)
  add_library(oi::eigen ALIAS oi_eigen)
  target_link_libraries(oi_eigen INTERFACE Eigen3::Eigen)
  target_compile_definitions(oi_eigen INTERFACE EIGEN_MPL2_ONLY)
endif()

# oi::genicam_features：用 Aravis 读写相机的 GenICam 参数（oi/genicam_features.h），相机驱动插件共用。
# 链接它就链接了 Aravis（LGPL，动态库）。
if(TARGET oi::aravis)
  add_library(oi_genicam_features STATIC src/genicam_features.cpp)
  add_library(oi::genicam_features ALIAS oi_genicam_features)
  target_include_directories(oi_genicam_features PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
  target_link_libraries(oi_genicam_features PUBLIC oi::core oi::aravis)
  set_target_properties(oi_genicam_features PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
endif()

# 006 相机标定和像素到毫米的换算

- 负责人：claude（Max 2026-12-08 指定）
- 分支：`claude/006-calibration-contract`（契约），之后的实现按 PR 拆分支
- 依赖：无。标定工具和对拍测试用 `dev-opencv` 预设编译（OpenCV 的 calib3d 已在 `vcpkg.json` 里）

## 目标

用标定板图片求出相机内参、畸变和测量平面的位置，存成一个标定文件；流程里的算子读这个文件，
把像素坐标换算成测量平面上的毫米坐标（`Pose2D` 的 `x_mm`、`y_mm`）。路线图阶段一的“OpenCV 标定”，
精度目标是尺寸测量配合标定达到 0.01 mm 级。

## 要做

1. **契约（单独一个 `[契约]` PR，先给 Max 批准）**：
   - 标定文件格式 v1（JSON，`"format": "openinspect.calibration"`）：图像尺寸、内参、畸变系数（OpenCV 的 k1、k2、p1、p2、k3 模型）、
     测量平面相对相机的位置、标定时的重投影误差、标定板规格等。写进 `docs/ARCHITECTURE.md`。
   - `core/include/oi/calibration.h`：加载标定文件，像素坐标和测量平面毫米坐标互相换算。
   - 算子怎么拿到标定：初步打算用 `calibration_path` 参数（按 `_path` 约定相对流程文件解析），在 `init()` 里加载；
     `Image::calibration_id` 用来核对图像和标定是否对应。在契约 PR 里定下来。
2. **核心实现**：换算全部用标准 C++ 写在核心里（核心不依赖 OpenCV），去畸变用迭代法；测试里和 OpenCV 的
   `cv::undistortPoints` 等结果对拍。
3. **标定工具 `oi_cli calibrate`**（`apps/oi_cli/calibrate.cpp`，只在带 OpenCV 时编译）：输入一组棋盘格图片和规格（角点行列数、格子边长 mm），
   再加一张平放在测量平面上的标定板图片确定平面，输出标定文件，并打印重投影误差。
   原计划单独做程序 `apps/oi_calib`，实现时改成了 `oi_cli` 的子命令：新增程序要改根 `CMakeLists.txt`（契约文件），
   而且少部署一个程序。
4. **算子 `calib.to_world`**：输入 `std::vector<Pose2D>`，按标定文件填上 `x_mm`、`y_mm` 和 `has_physical`。
   形状匹配的位姿和卡尺的边缘点（任务 005 的 `edges`）都是这个类型，都能用它换算。
   实现时多了一个输入 `image`：按契约要核对图像尺寸和相机 ID，防止拿错标定。
5. **测试**：在代码里按已知的相机模型合成棋盘格图片（不提交图片），标定后检查精度；中文路径的标定文件也要能读。

## 不做

- 卡尺直接输出毫米（005 和 006 都合并后另开小任务）。
- 圆点标定板、远心镜头模型、手眼标定、多相机拼接。

## 验收

- [x] 合成图片上重投影误差 < 0.1 像素；视野约 100 mm、约 0.05 mm/像素时，像素到毫米的换算误差 < 0.01 mm
  （`oi_calibrate_tests`：重投影约 0.03 像素，整个视野换算误差小于 0.005 mm）
- [x] 核心的换算和 OpenCV 对拍一致（`oi_calibration_cv_tests`，#15）
- [x] 三个平台 CI 通过，`python3 tools/check_licenses.py` 通过（#15、#17 和 `calib.to_world` 的 PR）

## 待确认

- 产线用的标定板是棋盘格还是圆点板？先只做棋盘格。
- 是否用远心镜头？用的话换算模型不同，需要另做。

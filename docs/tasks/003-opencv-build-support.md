# 003 OpenCV 编译支持（vcpkg + CI）

- 负责人：claude（Max 2026-12-07 指定）
- 分支：`claude/003-opencv-build`
- 依赖：无

## 目标

插件可以依赖 OpenCV，并且在 Mac、Windows、Linux 上本地和 CI 都能编译和测试。这是任务 002（形状匹配插件）的前提。

## 要做

1. `vcpkg.json` 固定 `builtin-baseline`，`opencv` feature 只启用需要的模块和特性（core、imgproc、calib3d、SIMD、多线程），
   不带图形界面和额外的图片编解码库。
2. 根 `CMakeLists.txt` 增加 `OI_WITH_OPENCV` 开关；预设 `dev-opencv`（Mac/Linux）和 `windows-msvc-opencv`。
3. `plugins/common/include/oi/cv_bridge.h`：`oi::Image` 与 `cv::Mat` 零拷贝互转，附测试。
4. CI 增加 `cpp-opencv` 任务，三个平台都编译 OpenCV 并跑测试，vcpkg 二进制包用 actions/cache 缓存。
5. 更新 `AGENTS.md` 第 4、8 节和 `third_party/dependencies.json`。

## 不做

- PNG/JPEG/TIFF 等图片编解码库（需要读写真实图片时再单独加，先登记许可证）。
- Intel IPP（免费但不开源）。

## 验收

- [ ] 三个平台的 `cpp-opencv` CI 任务通过
- [ ] `ctest --preset dev-opencv` 在 Mac 上通过
- [ ] `python3 tools/check_licenses.py` 通过

# 002 亚像素形状匹配插件（locate.shape_match）

- 负责人：待 Max 指定（建议 antigravity）
- 分支：`agy/002-shape-match-plugin`
- 依赖：任务 003（OpenCV 编译支持）。用 `dev-opencv` 预设编译，第一次需要先装 vcpkg，见 AGENTS.md 第 8 节

## 目标

把 shape_based_matching 的 subpixel 分支做成插件：输入图像和模板，输出 `std::vector<Pose2D>`。

## 要做

1. 把 <https://github.com/meiqua/shape_based_matching> 的 subpixel 分支源码放进
   `third_party/shape_based_matching/`，保留其 LICENSE（BSD-2-Clause）。
2. 新建 `plugins/locate_shape_match/`，算子名 `locate.shape_match`，许可证声明 `Apache-2.0 AND BSD-2-Clause`。
   在 `plugins/CMakeLists.txt` 的 `if(OI_WITH_OPENCV)` 里加 `add_subdirectory`；图像转换用 `oi/cv_bridge.h`
   （`oi_add_plugin(... LIBS oi::cv_bridge opencv_imgproc)`），不要自己拷贝像素。
3. 参数：模板图路径、角度范围、缩放范围、最低得分、最多目标数。
4. 用合成图写测试：已知平移和旋转，检查位置误差 < 0.1 像素、角度误差 < 0.1°。

## 不做

- 模板编辑界面。

## 验收

- [ ] Mac 上 `ctest --preset dev-opencv` 通过
- [ ] CI 的 `cpp-opencv` 三个平台通过
- [ ] 测试里的精度断言通过

## 注意

- shape_based_matching 需要的 OpenCV 模块如果 `vcpkg.json` 里没有启用，不要自己改 `vcpkg.json`，在 PR 里说明，由 Claude 另开契约 PR。
- Windows 上插件依赖的 OpenCV DLL 可能找不到（报 “找不到指定的模块”）。遇到就在 PR 里说明，由 Claude 改插件加载器。

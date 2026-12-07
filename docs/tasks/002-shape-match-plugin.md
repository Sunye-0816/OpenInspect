# 002 亚像素形状匹配插件（locate.shape_match）

- 负责人：待 Max 指定（建议 antigravity）
- 分支：`agy/002-shape-match-plugin`
- 依赖：OpenCV（已登记，vcpkg feature `opencv`）

## 目标

把 shape_based_matching 的 subpixel 分支做成插件：输入图像和模板，输出 `std::vector<Pose2D>`。

## 要做

1. 把 <https://github.com/meiqua/shape_based_matching> 的 subpixel 分支源码放进
   `third_party/shape_based_matching/`，保留其 LICENSE（BSD-2-Clause）。
2. 新建 `plugins/locate_shape_match/`，算子名 `locate.shape_match`，许可证声明 `Apache-2.0 AND BSD-2-Clause`。
3. 参数：模板图路径、角度范围、缩放范围、最低得分、最多目标数。
4. 用合成图写测试：已知平移和旋转，检查位置误差 < 0.1 像素、角度误差 < 0.1°。

## 不做

- 模板编辑界面。

## 验收

- [ ] Mac 和 Windows CI 通过
- [ ] 测试里的精度断言通过

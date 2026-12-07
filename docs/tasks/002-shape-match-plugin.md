# 002 亚像素形状匹配插件（locate.shape_match）

- 负责人：antigravity（Max 2026-12-07 指定）
- 分支：`agy/002-shape-match-plugin`
- 依赖：任务 003（OpenCV 编译支持）和依赖准备（Eigen、MIPP 的登记和 `oi_add_third_party_library`），都已在 `main` 上。
  用 `dev-opencv` 预设编译，第一次需要先装 vcpkg，见 AGENTS.md 第 8 节

## 目标

把 shape_based_matching 的 subpixel 分支（ICP + 亚像素边缘精修）做成插件：输入图像和模板，输出 `std::vector<Pose2D>`。

## 要做

1. **第三方源码**：从 <https://github.com/meiqua/shape_based_matching> 的 `subpixel` 分支取源码，放进
   `third_party/shape_based_matching/`。
   - 只拷贝编译需要的：`line2Dup.h`、`line2Dup.cpp`、`MIPP/`、`cuda_icp/` 里的 `.h` 和 `.cpp`（不要 `.cu`），以及 `LICENSE`。
   - 不拷贝测试图片、`match.png`、PDF 和 `test.cpp`（`test.cpp` 里的精修流程可以参考，照抄的部分也放进
     `third_party/shape_based_matching/`，不要混进插件自己的源文件）。
   - 新建 `third_party/shape_based_matching/NOTICE.md`，写明上游地址和 commit，以及各部分的来源和许可证
     （上游文件都没有版权声明，所以要我们补上）：
     - 整体：`LICENSE`（BSD-2-Clause）。
     - `line2Dup.*` 改自 OpenCV 的 linemod：BSD-3-Clause（Intel、Willow Garage），附许可证全文。
     - `cuda_icp/geometry.h` 改自 tinyrenderer：Zlib（Dmitry V. Sokolov），附许可证全文。
     - `cuda_icp/icp.h` 参考 Open3D：MIT，附许可证全文。
     - `MIPP/`：MIT；其中 `math/*_mathfun.h` 是 Zlib。
     这些已在 `third_party/dependencies.json` 登记，不需要再改登记表。
   - 上游源码保持原样。只有跨平台编译必须改的地方才改，每处加 `// OpenInspect:` 注释说明原因，并在 NOTICE.md 里列出。
2. **编译**：在插件的 `CMakeLists.txt` 里用 `oi_add_third_party_library`（`cmake/OiThirdParty.cmake`）把第三方源码
   编译成静态库，链接 `oi::eigen`、`opencv_core`、`opencv_imgproc`。
   - 不要加 `-march=native`、`-mfpu=neon`、`-fopenmp`，不开 CUDA。MIPP 会按编译器默认指令集选 SSE2（x64）或 NEON（arm64）。
   - 先不开 OpenMP：`line2Dup.cpp` 用了 `#pragma omp declare reduction`，MSVC 的 OpenMP 不支持。
3. **插件**：新建 `plugins/locate_shape_match/`，算子名 `locate.shape_match`，许可证声明
   `Apache-2.0 AND BSD-2-Clause AND BSD-3-Clause AND MIT AND Zlib AND MPL-2.0`（插件本身、shape_based_matching、
   MIPP、Eigen、OpenCV 和 zlib）。在 `plugins/CMakeLists.txt` 的 `if(OI_WITH_OPENCV)` 里加 `add_subdirectory`；
   图像转换用 `oi/cv_bridge.h`（`oi_add_plugin(... LIBS oi::cv_bridge ...)`），不要自己拷贝像素。
4. **参数**：模板图路径、角度范围、缩放范围、最低得分、最多目标数。
   - 模板图路径是 UTF-8，用 `oi/cv_imgio.h` 的 `readImageFile` 读取（插件链接 `oi::cv_imgio`），支持 PNG、JPEG、BMP；
     不要用 `cv::imread`，它在 Windows 上打不开中文路径。
5. **测试**：在代码里合成图像（不提交图片），已知平移和旋转，检查位置误差 < 0.1 像素、角度误差 < 0.1°。

## 不做

- 模板编辑界面。
- OpenMP、CUDA 加速。

## 验收

- [ ] Mac 上 `ctest --preset dev-opencv` 通过
- [ ] CI 的 `cpp-opencv` 三个平台通过
- [ ] 测试里的精度断言通过
- [ ] `python3 tools/check_licenses.py` 通过，`NOTICE.md` 齐全

## 注意

- 需要的 OpenCV 模块或新的第三方库如果 `vcpkg.json`、`dependencies.json` 里没有，不要自己改，在 PR 里说明，
  由 Claude 另开契约 PR。
- 第三方代码在 MSVC 上可能编译不过，Mac 上测不到，以 CI 的 Windows 结果为准；要改上游源码按第 1 条的规矩做。
- Windows 上插件依赖的 OpenCV DLL 可能找不到（报 “找不到指定的模块”）。遇到就在 PR 里说明，由 Claude 改插件加载器。

# 010 卡尺直接输出毫米

- 负责人：antigravity（Max 2026-12-08 在对话里要这张任务单给 Antigravity）
- 分支：`agy/010-caliper-mm`
- 依赖：任务 008 的收尾 PR（默认 `sigma` 改成 1.5，分支 `agy/008-caliper-default-sigma`）。两边改同一个文件，
  本任务的分支叠在那个分支上开，等它合并后再 rebase 到 `main`

## 目标

`measure.caliper` 和 `measure.caliper_fixtured` 给了标定文件时，直接输出毫米：测量值和上下限都按毫米算，
边缘点同时带上测量平面上的毫米坐标。这样流程不用再接 `calib.to_world`，`io.modbus_tcp` 写给 PLC 的就是毫米值。

## 现状

- 卡尺的测量值是像素：`edge` 模式是边缘点相对卡尺中心、沿搜索方向的有符号距离，`pair` 模式是两条边的距离。
  `edges` 输出边缘点的像素坐标，`has_physical` 为 false。
- 现在要毫米只能在后面接 `calib.to_world`（示例 `tests/data/cli/caliper_mm.json`），但它只换算点的坐标，
  测量值和判定还是像素。
- 核心的 `oi/calibration.h` 已经有 `loadCalibrationFile` 和 `pixelToPlane`（像素点换算成测量平面上的毫米坐标，
  考虑畸变和平面倾斜），`calib.to_world`（`plugins/calib_to_world/to_world_op.cpp`）是现成的用法。

## 要做

1. **新参数** `calibration_path`（字符串，默认空），两个算子都加。
   - 为空时行为和现在完全一样，单位是 `px`。
   - 不为空时在 `init()` 里用 `loadCalibrationFile` 读入，读不了就让 `init()` 返回错误，消息里带参数名。
     名字以 `_path` 结尾，流程会把相对路径按流程文件所在目录解析，不用自己处理。
2. **毫米模式下的 `run()`**：
   - 先照常在图像上找边，搜索用的 `center_x`、`center_y`、`length`、`width`、`min_contrast` 仍然是像素。
   - 核对图像和标定：尺寸必须和标定时相同；图像和标定的 `camera_id` 都不为空时必须相同。不符时返回
     `kInvalidArgument`，消息照 `calib.to_world` 的写法。
   - 用 `pixelToPlane` 把卡尺中心和边缘点换算成测量平面上的毫米坐标 P(·)：
     - `edge` 模式：值 = sign(像素距离) × ‖P(边缘点) − P(卡尺中心)‖；
     - `pair` 模式：值 = ‖P(后一条边) − P(前一条边)‖。
   - 测量的 `unit` 写 `mm`，`lower`、`upper` 按毫米和值比较（判定逻辑不变）。
   - `edges` 里的每个点填上 `x_mm`、`y_mm`，`has_physical` 为 true；`angle_deg` 仍是图像上的角度。
   - 任何一个点的视线和测量平面没有交点（`pixelToPlane` 返回 false）：测量值为 NaN、判定 FAIL（和找不到边一样），
     该点 `has_physical` 为 false、毫米坐标为 NaN。
3. **说明**：参数说明写清楚 `lower`、`upper` 的单位跟着输出走（有 `calibration_path` 时是毫米）；
   两个算子的 `summary` 补一句毫米模式的算法。插件版本号的次版本加一。
   `docs/ARCHITECTURE.md` 讲 `oi_cli` 的地方补一句：卡尺给了 `calibration_path` 就直接输出毫米。
4. **测试**（`tests/opencv/test_caliper.cpp`，标定文件在测试里用 `oi::calibrationToJson` 写进临时目录，
   目录名带中文，写法照 `tests/plugins/test_calib_to_world.cpp`）：
   - 相机正对测量平面、0.5 mm/像素、无畸变：两种模式、两个算子的毫米值都等于像素值 × 0.5，误差 < 1e-9；
     上下限按毫米判定 PASS 和 FAIL 各一次；`edges` 的毫米坐标正确。
   - 倾斜且有畸变的标定：同一张图先不带标定跑一次拿到像素边缘点，测试里自己用 `pixelToPlane` 按上面的公式算一遍，
     和带标定的输出比较，误差 < 1e-9 mm。
   - 图像尺寸不对、`camera_id` 不对返回 `kInvalidArgument`；标定文件不存在或格式错时 `init()` 失败；
     边缘点视线碰不到平面时值为 NaN、判定 FAIL（可以借用 `test_calib_to_world.cpp` 里倾斜 70° 的平面）。
   - 不带 `calibration_path` 时，现有测试一律不改、照常通过。
   - `oi_cli`：新增 `tests/data/cli/caliper_direct_mm.json`，卡尺直接用相对路径引用现有的 `step64.calib.json`，
     在 `tests/CMakeLists.txt` 里照 `oi_cli_run_caliper_mm` 加一条 `oi_add_cli_test`。边在 x = 30.5，
     卡尺中心 (32, 15.5)，所以输出应为 `edge_x = -0.75 mm`，边缘点 `x_mm=-0.5000`。

## 不做

- 不改契约文件，不改 `calib.to_world`。
- 不把搜索参数（中心、长度、宽度）改成毫米，不做测量平面上的角度换算（以后另开任务）。
- 不把卡尺代码挪成公共代码：找线找圆（Claude 负责）要复用卡尺的边缘提取，等本任务合并后再挪。

## 验收

- [ ] 正对相机：毫米值 = 像素值 × 0.5，误差 < 1e-9；倾斜带畸变：与 `pixelToPlane` 逐点算的结果一致，误差 < 1e-9 mm
- [ ] 尺寸、相机 ID 核对，标定文件读不了，视线碰不到平面，都按上面的约定处理并有测试
- [ ] 不带 `calibration_path` 时输出和现在逐位相同（现有测试不改）
- [ ] `oi_cli` 用相对路径引用标定文件的测试通过
- [ ] Mac 上 `ctest --preset dev-opencv` 通过，CI 三个平台通过，`python3 tools/check_licenses.py` 通过

## 待确认

- 无

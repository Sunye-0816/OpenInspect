# 005 卡尺测量与公差判定插件（measure.caliper）

- 负责人：antigravity（Max 2026-12-08 指定）
- 分支：`agy/005-caliper-plugin`
- 依赖：无（OpenCV 编译支持已在 `main` 上）。用 `dev-opencv` 预设编译

## 目标

在一条线段上找亚像素边缘，测边缘位置或两条边之间的宽度，并按公差判定 PASS/FAIL。
卡尺可以跟随 `locate.shape_match` 找到的位姿移动，这样流程能从“找零件”一路跑到“尺寸合格不合格”（路线图阶段一）。

## 要做

1. **插件**：新建 `plugins/measure_caliper/`（编译成 `oi_plugin_measure_caliper`），在 `plugins/CMakeLists.txt` 的
   `if(OI_WITH_OPENCV)` 里加 `add_subdirectory`，链接 `oi::cv_bridge` 和 `opencv_imgproc`。
   一个插件注册两个算子（`oi_register_plugin` 里调用两次 `registry->add`）：
   - `measure.caliper`：输入 `image`（`Image`）。卡尺位置写在图像坐标里。
   - `measure.caliper_fixtured`：输入 `image`（`Image`）和 `poses`（`std::vector<Pose2D>`，可以直接接
     `locate.shape_match` 的输出），用第 `pose_index` 个位姿。卡尺位置写在夹具坐标里，见第 3 条。

   两个算子的输出都是 `measurements`（`std::vector<Measurement>`，一项）和 `edges`（`std::vector<Pose2D>`，
   找到的边缘点）。许可证声明 `Apache-2.0 AND Zlib`（插件本身和 OpenCV；OpenCV core 链接了 zlib）。

2. **参数**（两个算子相同，`pose_index` 只有 `measure.caliper_fixtured` 有）：

   | 参数 | 类型和默认值 | 含义 |
   |---|---|---|
   | `center_x`、`center_y` | double，0 | 卡尺中心 |
   | `angle_deg` | double，0，范围 -360~360 | 搜索方向。与 `Pose2D::angle_deg` 相同，在图像上看逆时针为正 |
   | `length` | double，100，范围 3~100000 | 沿搜索方向的长度（像素） |
   | `width` | double，10，范围 1~100000 | 垂直方向的投影宽度（像素），在这个宽度上求平均以压低噪声 |
   | `polarity` | string，`any` | `dark_to_light`、`light_to_dark` 或 `any`，沿搜索方向看 |
   | `mode` | string，`edge` | `edge` 测一条边的位置；`pair` 测一对边之间的宽度 |
   | `select` | string，`first` | 有多个候选时选哪个：`first`、`last` 或 `strongest` |
   | `sigma` | double，1.0，范围 0.3~20 | 沿搜索方向的高斯平滑 |
   | `min_contrast` | double，20，范围 1~65535 | 边缘的最小梯度（灰度/像素） |
   | `name` | string，`caliper` | 输出的测量名 |
   | `lower`、`upper` | double，0 | 公差上下限。两个都是 0 表示不判定 |
   | `pose_index` | int，0，范围 0~1000 | 用第几个位姿 |

   字符串参数的取值、`lower > upper` 等问题在 `init()` 里报 `kInvalidArgument`，错误信息写明参数名。

3. **坐标约定**（写进 `OperatorInfo::summary`）：
   - 搜索方向 d = (cos θ, −sin θ)，θ 为 `angle_deg`；垂直方向 n = (sin θ, cos θ)。这与
     `cv::getRotationMatrix2D` 的旋转部分 R(θ) 一致：d = R(θ)·(1, 0)，n = R(θ)·(0, 1)。
   - `measure.caliper_fixtured` 的夹具坐标以位姿的参考点为原点：卡尺中心 = (x_px, y_px) + scale·R(pose 角度)·(center_x, center_y)，
     搜索角度 = `angle_deg` + 位姿角度，长度和宽度乘以 scale。`locate.shape_match` 的参考点是模板图的 (宽/2, 高/2)，
     所以模板图上的点 (tx, ty) 对应夹具坐标 (tx − 宽/2, ty − 高/2)。
   - `edge` 模式的测量值是所选边缘相对卡尺中心、沿 d 的有符号距离；`pair` 模式是一对边之间的距离。
     一对边由一条极性符合 `polarity` 的边和它后面第一条极性相反的边组成（`any` 时由前一条边决定），
     配好一对后从这对的后一条边之后接着找；`strongest` 选两条边梯度绝对值之和最大的一对。
     单位都是 `px`（图像像素，夹具坐标下也不除以 scale；毫米换算等任务 006）。
   - `edges` 输出：`edge` 模式一个点，`pair` 模式两个点（前、后）；`angle_deg` 为图像上的搜索角度，
     `score` 为梯度除以满量程（U8 为 255，U16 为 65535），超过 1 记为 1。

4. **算法**：按 1 像素步长、双线性插值把卡尺矩形采样成 L×W 的小图（L、W 为长、宽四舍五入，
   `cv::warpAffine` 加 `WARP_INVERSE_MAP`），小图像素 (u, v) 对应图像点 中心 + (u − (L−1)/2)·d + (v − (W−1)/2)·n。
   沿宽度方向求平均得到一维剖面，高斯平滑后用中心差分求梯度，在梯度的局部极值上用三点抛物线插值得到亚像素位置，
   剖面下标 i 对应的位置是 i − (L−1)/2。
   只接受单通道 U8、U16 图像，其它在 `run()` 里报 `kInvalidArgument`。
   每张图都要跑的路径上不新分配内存（采样小图、剖面等缓冲放在成员变量里复用）。

5. **找不到不是错误**：卡尺矩形有角超出图像、没有满足条件的边或边对、位姿不够 `pose_index + 1` 个时，`run()` 仍返回 OK，
   测量值为 NaN、判定为 FAIL，`edges` 为空。只有输入类型不对这类问题才返回错误。

6. **测试** `tests/opencv/test_caliper.cpp`：在代码里合成图像（不提交图片），任意角度的边用 16 倍超采样画好再缩小。
   1. 竖直台阶边在 x = 100.3：`dark_to_light` 测得位置 0.3，误差 < 0.05 像素；`light_to_dark` 找不到；
      `angle_deg` = 180 时 `light_to_dark` 测得 −0.3。
   2. 亮条从 x = 80.25 到 120.75：`pair` 宽度 40.5，误差 < 0.05；`edge` 模式下 `first`、`last`、`strongest` 选对。
   3. 0、13、30、45、77、135、200 度的亮条（中心带亚像素偏移），宽度和中心误差 < 0.1 像素（45 度左右双线性插值本身就有约 0.07 像素的误差）。
      用 −θ 测同一根条结果明显不同，以此固定角度方向。
   4. `measure.caliper_fixtured`：位姿 (200.4, 150.7, 25°)，scale 取 1.0 和 1.2，结果与把卡尺换算到图像坐标后用
      `measure.caliper` 测的结果一致（差 < 0.001）；`pose_index` 超出范围时为 NaN 和 FAIL。
   5. 加 σ = 3 灰度的高斯噪声重复 100 次（固定随机种子）：宽度的标准差和均值误差都 < 0.05 像素。
   6. 越界、平坦图像为 NaN 和 FAIL；公差的 PASS、FAIL 各一例；`lower = upper = 0` 时判定为 `kUnknown`。
   7. 参数错误和三通道图像报错。
   8. 用 `oi::Flow::fromJson` 加载一个含 `measure.caliper` 的流程并跑一次，确认端口和参数类型都能通过流程校验。

## 不做

- 毫米换算（等任务 006 的标定）。
- 多把卡尺拟合直线、圆（找线、找圆），点到线距离等几何测量。以后另开任务。
- 图形界面里画卡尺。

## 验收

- [x] Mac 上 `ctest --preset dev-opencv` 通过
- [x] CI 的 `cpp-opencv` 三个平台通过
- [x] 测试里的精度断言通过，PR 描述写明 Mac 上一把长 200、宽 40 的卡尺每次 `run()` 的耗时
  （Release 约 16 微秒，Debug 约 1.2 毫秒）
- [x] `python3 tools/check_licenses.py` 通过

PR #16 于 2026-12-08 合并。采样点不在像素中心时的精度测试见任务 007。

## 待确认

- 无

# 011 找线和找圆（measure.find_line、measure.find_circle）

- 负责人：PR 2 是 claude（已开 PR #30）；PR 1、3、4 是 antigravity（Max 2026-12-08 先把找线派给 Claude，
  当天 Claude 额度用完，Max 让 Claude 把 Antigravity 能做的写成任务单，剩下的部分改由 Antigravity 做）
- 分支：按 PR 拆，见“分几个 PR”
- 依赖：PR 1 现在就能做；PR 3 要等任务 010（PR #29）合并，两边都改卡尺；PR 4 要等 PR 1~3 都合并

## 目标

沿一条线段或一段圆弧摆一排卡尺，用找到的亚像素边缘点稳健地拟合直线或圆，输出几何结果和带公差判定的测量值
（直线的角度、圆的直径）。和卡尺一样可以跟随 `locate.shape_match` 的位姿移动，给了标定文件就直接输出毫米。
这是路线图阶段一剩下的“亚像素边缘拟合”。

## 现状

- `measure.caliper`（`plugins/measure_caliper/caliper_op.cpp`）一次只测一把卡尺。采样、平滑、求梯度、找边、
  选边都写在算子类里，别的插件没法复用。
- `oi::Value` 是封闭的 variant，没有直线和圆的类型。
- 任务 010 正在给卡尺加 `calibration_path`（毫米模式），改的也是 `caliper_op.cpp`。

## 分几个 PR

| PR | 分支 | 内容 | 什么时候做 |
|---|---|---|---|
| 1 | `agy/011-geometry-types` | [契约] `types.h` 新增 `Line2D`、`Circle2D`，ABI 版本 1 改 2 | 现在，Max 批准后合并 |
| 2 | `claude/011-geom-fit` | 稳健拟合直线和圆的公共代码 `oi::geom_fit` | 已开 PR #30 |
| 3 | `agy/011-edge-core` | 卡尺的一维边缘提取挪成公共代码 `oi::edge_core` | 任务 010 合并后 |
| 4 | `agy/011-find-line-circle` | 插件 `measure_fit`：找线、找圆共四个算子 | 1~3 合并后 |

## 要做

### 1. 数据类型（契约 PR）

在 `core/include/oi/types.h` 加两个结构，`Value` 末尾加 `std::vector<Line2D>`、`std::vector<Circle2D>`，
`plugin_api.h` 的 `OI_PLUGIN_ABI_VERSION` 从 1 改成 2：

```cpp
// 直线（找线的结果），用直线上的两个端点表示，方向从 p1 指向 p2。
struct Line2D {
    Point2D p1_px, p2_px;  // 图像像素坐标
    Point2D p1_mm, p2_mm;  // 测量平面上的毫米坐标，has_physical 为 true 时才有效
    bool has_physical = false;
    double rms = 0.0;      // 参与拟合的点到直线距离的均方根；has_physical 为 true 时是毫米，否则是像素
    double score = 0.0;    // 0~1：参与拟合的点数 / 卡尺数
};

// 圆（找圆的结果）。
struct Circle2D {
    Point2D center_px;     // 图像像素坐标
    double radius_px = 0.0;
    Point2D center_mm;     // 测量平面上的毫米坐标，has_physical 为 true 时才有效
    double radius_mm = 0.0;
    bool has_physical = false;
    double rms = 0.0;      // 参与拟合的点到圆周距离的均方根，单位同上
    double score = 0.0;    // 0~1：参与拟合的点数 / 卡尺数
};
```

同一个 PR 里顺带改：`core/src/flow.cpp` 的类型名表加两项，`oi_cli run` 能打印这两种值，
核心测试覆盖 `Context` 存取和流程端口类型校验。

### 2. 稳健拟合（`plugins/common/include/oi/geom_fit.h`，CMake 目标 `oi::geom_fit`，已在 PR #30 实现）

只用标准 C++，不依赖 OpenCV：

- 初值要对离群点稳健，而且是确定的（同样的输入结果逐位相同）：用最小中值法，直线取点对、圆取三点组，
  组合数不超过 300 时全部遍历，超过时用固定种子的伪随机序列抽 300 组，取残差平方中值最小的一组。
- 残差绝对值不超过 `outlier_px` 的点为内点。直线用内点做正交最小二乘；圆用内点做几何距离最小二乘
  （最小化 Σ(‖p − c‖ − r)²，以代数拟合为初值迭代）。用新结果重新选内点，直到内点不再变化（最多 10 轮）。
- 内点少于 `min_points` 时报告没找到。
- 测试：无噪声时精确还原（误差 < 1e-9）；30% 离群点时结果和去掉离群点后一样；点共线、重合等退化输入不崩溃，报告没找到。

### 3. 卡尺边缘提取挪成公共代码（任务 010 合并后）

把 `caliper_op.cpp` 里从采样小图到选出边缘的那部分（求平均剖面、高斯平滑、中心差分、找局部极值、
三点抛物线插值、按 `first`/`last`/`strongest` 选边和配对）挪到 `plugins/common/oi/edge_core.h`
（目标 `oi::edge_core`）。采样也提供两种：矩形（现在的 `warpAffine`）和圆弧（见第 5 条）。
卡尺插件改用公共代码，**输出逐位不变**，现有卡尺测试一律不改。缓冲区照样复用，不在每张图上分配内存。

### 4. 算子（插件 `plugins/measure_fit/`，编译成 `oi_plugin_measure_fit`）

一个插件注册四个算子，许可证声明和卡尺一样是 `Apache-2.0 AND Zlib`。拟合用 `oi::geom_fit` 的
`RobustLineFitter`、`RobustCircleFitter`（在 `init()` 里 `reserve(num_calipers)`）；毫米模式下的重拟合用
`fitLine`、`fitCircle`，`fitCircle` 可以拿像素结果换算到测量平面上的圆作初值。

| 算子 | 输入 | 输出 |
|---|---|---|
| `measure.find_line` | `image` | `lines`（`std::vector<Line2D>`）、`measurements`、`edges`、`outliers` |
| `measure.find_line_fixtured` | `image`、`poses` | 同上 |
| `measure.find_circle` | `image` | `circles`（`std::vector<Circle2D>`）、`measurements`、`edges`、`outliers` |
| `measure.find_circle_fixtured` | `image`、`poses` | 同上 |

- `lines`、`circles` 找到时一项，没找到时为空。`measurements` 总是一项。
- `edges` 是参与拟合的边缘点，`outliers` 是找到了但被当成离群点去掉的点（都是 `std::vector<Pose2D>`，
  `angle_deg` 是那把卡尺在图像上的搜索角度，`score` 的算法和卡尺相同）。
- 带 `_fixtured` 的两个算子按第 `pose_index` 个位姿换算位置，规则和 `measure.caliper_fixtured` 相同：
  点 = 位姿参考点 + scale·R(位姿角度)·(x, y)，角度加上位姿角度，长度和半径乘以 scale。

**参数**（四个算子共有）：

| 参数 | 类型和默认值 | 含义 |
|---|---|---|
| `num_calipers` | int，找线 10、找圆 16，范围 3~1000 | 卡尺数 |
| `search_length` | double，30，范围 3~100000 | 每把卡尺沿搜索方向的长度（像素） |
| `projection_length` | double，10，范围 1~100000 | 每把卡尺的投影宽度（像素），在这个宽度上求平均 |
| `polarity` | string，`any` | 沿搜索方向看：`dark_to_light`、`light_to_dark` 或 `any` |
| `select` | string，`first` | 一把卡尺里有多个候选时选哪个：`first`、`last` 或 `strongest` |
| `sigma`、`min_contrast` | double，1.5、20 | 和卡尺相同 |
| `outlier_px` | double，1.0，范围 0.01~1000 | 离群点门限：点到拟合结果的距离（像素） |
| `min_points` | int，找线 3、找圆 4，范围 2~1000（找圆 3~1000） | 参与拟合的点至少几个，不能超过 `num_calipers` |
| `name` | string，`line` / `circle` | 输出的测量名 |
| `lower`、`upper` | double，0 | 公差。两个都是 0 表示不判定；单位跟着测量值走 |
| `calibration_path` | string，空 | 给了就输出毫米，规则同任务 010 |
| `pose_index` | int，0，范围 0~1000 | 只有带 `_fixtured` 的算子有 |

找线另有 `start_x`、`start_y`、`end_x`、`end_y`（double，默认 0、0、100、0）：期望的直线段，长度不小于 1 像素。
找圆另有 `center_x`、`center_y`（double，0）、`radius`（double，50，范围 1~100000）、
`start_angle_deg`（double，0，范围 -360~360）、`span_deg`（double，360，范围 1~360）、
`search_direction`（string，`outward` 或 `inward`，默认 `outward`）。

### 5. 卡尺怎么摆、结果怎么算（写进 `OperatorInfo::summary`）

- **找线**：线段 S→E，长 Ls，方向 u = (E − S)/Ls，线段角 α = atan2(−u_y, u_x)。第 k 把卡尺（k 从 0 开始）
  中心在 S + (k + 0.5)·(Ls / N)·u，搜索角 θ = α − 90°，即搜索方向 d = (sin α, cos α)：
  从起点望向终点，卡尺从左手边往右手边搜。交换起点和终点就反过来搜。用矩形采样。
- **找圆**：第 k 把卡尺在角度 φ_k = `start_angle_deg` + (k + 0.5)·`span_deg` / N（图像上逆时针为正），
  中心在 C + R·(cos φ_k, −sin φ_k)，`outward` 时沿半径向外搜，`inward` 向内。
  用**圆弧采样**：小图的第 i 行第 j 列对应 C + (R + s_i)·(cos(φ_k + t_j/R), −sin(φ_k + t_j/R))，
  s_i 是沿搜索方向的位置，t_j = j − (W − 1)/2 是沿圆弧的位置。这样求平均是在同一半径上平均，
  不会因为圆弧弯曲把边拉偏（矩形卡尺平均下来半径偏小约 W²/(24R)，W = 10、R = 60 时约 0.07 像素）。
- 每把卡尺只找一条边（没有 `pair` 模式），越界或没找到的卡尺跳过。
- **测量值**：
  - 找线：p1→p2 的角度 atan2(−Δy, Δx)，单位 `deg`，范围 (−180, 180]，在图像上看逆时针为正。
  - 找圆：直径 2r，单位 `px`（毫米模式为 `mm`）。
- **直线端点**：p1、p2 是搜索线段起点和终点在拟合直线上的垂足。
- **毫米模式**：图像尺寸、相机 ID 的核对和任务 010 相同。内点照样在图像上按 `outlier_px` 选，
  然后把内点用 `pixelToPlane` 换算到测量平面上再拟合一次，得到 `_mm` 字段和测量值；
  直线角度在测量平面上用同一个公式算。像素字段仍是图像上拟合的结果，供显示用。
  有内点换算不了时：测量值为 NaN、判定 FAIL，几何结果只留像素字段（`has_physical` 为 false）。
- **找不到不是错误**：内点不够 `min_points`、位姿不够 `pose_index + 1` 个时，`run()` 仍返回 OK，
  `lines`/`circles` 为空，测量值为 NaN、判定 FAIL，`edges` 为空，`outliers` 放所有找到的点。
  只接受单通道 U8、U16 图像。每张图都跑的路径上不分配内存。

### 6. 测试（图像在代码里合成，不提交图片；直线边用精确面积渲染，圆用 16 倍超采样）

1. 找线：0、13、30、45、77、135、200 度的台阶边（带亚像素偏移），线段长 200、20 把卡尺：
   线段中点处的位置误差 < 0.05 像素，角度误差 < 0.02°。交换起点终点后角度差 180°。
2. 找圆：圆心 (200.37, 150.62)、半径 60.4 的亮盘，24 把卡尺：整圆时圆心误差 < 0.03、直径误差 < 0.05 像素；
   半圆（`span_deg` 180）时圆心 < 0.05、直径 < 0.1 像素。`inward` 和 `outward` 都测；
   期望圆心偏离真实圆心 3 像素时仍满足整圆的指标。
3. 噪声（8 位图、对比度 160、σ = 3，固定种子重复 100 次）：直线位置和角度、圆心和直径的标准差都 < 0.02（像素或度）。
4. 离群点：在 30% 的卡尺上放干扰斑点让它们选错边，结果仍满足第 1、2 条的指标，`outliers` 正好是这些点。
5. 带 `_fixtured` 的算子：位姿 (200.4, 150.7, 25°)、scale 1.0 和 1.2，结果和把参数换算到图像坐标后
   用不带夹具的算子测的一致（差 < 0.001 像素）；`pose_index` 超出范围时为 NaN 和 FAIL。
6. 毫米模式：正对相机、0.5 mm/像素时毫米结果 = 像素结果 × 0.5（误差 < 1e-9）；倾斜带畸变时和测试里
   自己用 `pixelToPlane` 加 `oi::geom_fit` 算的一致（误差 < 1e-9 mm）；尺寸、相机 ID 不符报错。
7. 参数错误（`min_points` 大于 `num_calipers`、线段太短、字符串取值不对等）和三通道图像报错，消息写明参数名。
8. 用 `oi::Flow::fromJson` 跑一个流程；`oi_cli` 加一个找圆的示例流程和 CTest（合成的小 PGM 放 `tests/data/cli/`）。

### 7. 文档

`docs/ARCHITECTURE.md` 补一节找线找圆：卡尺怎么摆、圆弧采样、输出和毫米模式；示例流程写进讲 `oi_cli` 的地方。

## 不做

- 几何测量（点到线距离、两线夹角和交点、圆心距等）：另开任务，用这里的 `Line2D`、`Circle2D`。
- 椭圆，一次找多条线或多个圆，卡尺的 `pair` 模式。
- 搜索参数用毫米，图形界面里画卡尺。

## 验收

- [ ] 契约 PR 由 Max 批准合并
- [ ] 第 6 条的精度、噪声、离群点、夹具、毫米模式、出错处理都有测试并通过
- [ ] 卡尺改用公共代码后输出逐位不变，现有卡尺测试一律不改
- [ ] PR 描述写明 Release 下的耗时，目标是找线（20 把 30×10）和找圆（24 把 30×10）每次 `run()` 都在 1 ms 以内
- [ ] CI 三个平台通过，`python3 tools/check_licenses.py` 通过

## 待确认

- 数据类型：Max 2026-12-08 在卡片上选了“新增 Line2D 和 Circle2D”，按第 1 条做。
- 直线的测量值先只给角度、圆只给直径；直线度、圆度等以后放进几何测量任务。
- 实现中发现第 6 条的精度指标定得不合理时，在 PR 里写明实测数据，由 Max 决定，不要自己放宽。

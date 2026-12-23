# 027 分割：RF-DETR-Seg 导出、算子 segment.rf_detr、画轮廓、按个数和面积判定

- 负责人：antigravity 写导出工具和分割算子，codex 写轮廓显示和判定算子，claude 写契约并审查（Max 2026-12-23 在
  本任务单 PR 的卡片上选“批准，不下载权重”）
- 分支：六个 PR。
  1. `claude/project-thread-e5njdi`：[契约]（本任务单合并后开）
  2. `agy/027-export-seg`：导出工具（不等第 1 个，可以先开始）
  3. `agy/027-rfdetr-common`：把 `detect.rf_detr` 里共用的代码抽出来，行为不变
  4. `agy/027-segment-op`：分割算子（等 1、3 合并）
  5. `codex/027-contours`：服务、`oi_cli` 和界面画轮廓（等 1 合并）
  6. `codex/027-judge-detections`：判定算子（等 1 合并，和 5 互不依赖）
- 依赖：任务 016（`detect.rf_detr`）、019（`oi::model_input`）、023（结果叠加）

## 目标

用 rfdetr 把 RF-DETR-Seg 导出成 `model.onnx` 加 `model.json`；C++ 算子 `segment.rf_detr` 通过推理后端跑它，给出每个
零件或缺陷的类别、得分、框、掩膜和轮廓，和 rfdetr 的 `predict()` 一致；运行画面、试跑和记录页把轮廓画在图上；再按
个数和面积判 OK/NG，结果能进总判定、能发给 PLC。

第 6 个 PR 是现在缺的一环：总判定只看 `Measurement`，而检测、分割都只输出 `Detection`，没有算子把它变成判定。
没有它，模型找到缺陷也判不了 NG。它对 `detect.rf_detr` 的结果同样能用。

## 权重和许可证（先读）

- 代码：rfdetr（Apache-2.0）已登记为 approved，含全部分割尺寸。`rfdetr[plus]` 里的检测 XL、2XL 等是 PML 付费许可，
  不能用；**分割的 XL、2XL 在 rfdetr 主包里，是 Apache-2.0**
  （[rfdetr 说明](https://github.com/roboflow/rf-detr)），可以用。
- 官方分割权重：声明 Apache-2.0，但[论文](https://arxiv.org/pdf/2511.09554v2)写明先在 Objects365（用 SAM 2 生成的
  掩膜）上预训练，和检测权重是同一个问题。沿用 Max 2026-12-09 的决定，保持 `pending`：只用于开发、测试和对比，
  不随产品发布，也不用来初始化要发布的模型。
- **开发时不下载官方分割权重**（Max 2026-12-23 定：不在 Mac 上下载，软件做好以后由他在工控机上装好再跑权重）。验证导出、
  和 rfdetr 对比、测耗时都用随机初始化的模型：
  `rfdetr.RFDETRSegNano(pretrain_weights=None, device="cpu")`。它能查出算得对不对、要多久，看不出真实图片上的效果。
  注意不带 `pretrain_weights=None` 时 rfdetr 会自动下载，不带 `--checkpoint` 运行导出工具也会下载，都不要这样跑。
  要走一遍导出工具，先把随机模型存成检查点，再用 `--checkpoint` 导出（在云端试过，存下的参数能原样读回来）：
  `torch.save({"model": model.model.model.state_dict(), "args": {}}, "random-seg-nano.pth")`。
- 官方权重在工控机上只用来试效果和测速度；**正式给客户用还要有自己训练的分割模型**，训练工具是清单上的下一项，
  不在这里做。

## 调研结论（rfdetr 1.13.2，2026-12-12 发布）

2026-12-23 在云端用随机初始化的模型实际导出过（没有下载权重）。导出参数和 016 一样，得到单个文件、opset 17：

| 尺寸 | rfdetr 类 | 输入 R | Q | 掩膜 M（= R / 4） | 估计耗时 |
|---|---|---:|---:|---:|---:|
| `seg-nano` | `RFDETRSegNano` | 312 | 100 | 78 | 约 140 ms |
| `seg-small` | `RFDETRSegSmall` | 384 | 100 | 96 | 约 205 ms |
| `seg-medium` | `RFDETRSegMedium` | 432 | 200 | 108 | 约 280 ms |
| `seg-large` | `RFDETRSegLarge` | 504 | 200 | 126 | 约 395 ms |
| `seg-xlarge` | `RFDETRSegXLarge` | 624 | 300 | 156 | 约 700 ms |
| `seg-2xlarge` | `RFDETRSeg2XLarge` | 768 | 300 | 192 | 约 1250 ms |

- “估计耗时”是 Mac M2 CPU 上只算推理的估计值：在云端 CPU 上测出各尺寸和检测 Nano 的耗时比，再乘以检测 Nano 在 M2 上
  实测的 111 ms。真实数字由第 4 个 PR 测。节拍要求是含采图 200 ms，所以只用 CPU 时基本只能选 Nano。
- 输入 `input` `[1, 3, R, R]`；输出 `dets` `[1, Q, 4]`、`labels` `[1, Q, C]`（两个和检测模型相同）、`masks`
  `[1, Q, M, M]`，都是 float32、固定形状。`masks` 是 logits，没有过 sigmoid。ONNX Runtime 和 OpenVINO 都能跑，
  三个输出的最大差不超过 7e-5（Nano，随机参数）。
- 预处理和检测相同；`num_select` 等于 Q。`model.json` 的格式（版本 2）不用改：`task` 写 `segment`，`architecture` 写
  `rf-detr-seg-medium` 这样的名字。
- rfdetr 的后处理：选查询、得分、框都和检测一样；掩膜取这个查询的 M × M 图，双线性放大到原图尺寸
  （`align_corners=False`，等同 OpenCV 的 `INTER_LINEAR`），**大于 0** 的像素是目标。掩膜不按框裁剪。
- **掩膜很粗**：2448 × 2048 的图用 Medium，一个掩膜格子约合 23 × 19 个原图像素。轮廓适合看位置、形状和估面积，
  不能代替卡尺、找线找圆做尺寸测量；比一个格子还小的缺陷基本分不出来。

## 要做

### 1. [契约] 掩膜的位置、轮廓和接口写法（`claude/project-thread-e5njdi`）

- `core/include/oi/types.h` 的 `Detection`（`OI_PLUGIN_ABI_VERSION` 5 → 6）：
  - `mask` 写明约定：U8 单通道，0/255，只截取目标所在的那一块，不是整张图；没做分割或者没有目标像素时为空。
    500 万像素的图，每个目标存整张掩膜要 5 MB，几十个目标就太大。
  - 加 `int mask_x`、`int mask_y`：`mask` 左上角的像素在原图里的列、行，默认 0。
  - 加 `std::vector<std::vector<Point2D>> contours`：原图坐标的轮廓，外轮廓和孔都在里面，每条首尾不重复；填充时用
    奇偶规则。没做分割时为空。
- `docs/api/service-api.md` 第 6 节，只加字段，接口版本不变：
  - `mask` 里加 `x`、`y`。
  - 加 `contours`：每条轮廓写成一个平铺的数组 `[x1, y1, x2, y2, ...]`，坐标保留到 0.1 像素，是整数就写成整数；没有
    轮廓时是空数组。不用 `{"x", "y"}` 的写法，因为每件的结果都要存进运行记录，这样能省一半以上。
- `AGENTS.md`：第 1 节写清楚排除的是 RF-DETR **检测**的 XL/2XL；第 2 节分割一行写明官方权重只用于开发测试；第 4 节的
  插件命名例子加 `segment.rf_detr`、`judge.detections`。
- `third_party/dependencies.json`：更新 RF-DETR 权重的说明（论文已确认分割用 Objects365 预训练），状态不变。

### 2. 导出工具支持分割（`agy/027-export-seg`）

改 `python/oi_tools/export_rfdetr.py`：

```sh
python3 -m oi_tools.export_rfdetr --variant seg-medium --out ~/oi-models/rf-detr-seg-medium-coco
python3 -m oi_tools.export_rfdetr --variant seg-small --checkpoint best.pth --license Apache-2.0 --out ~/oi-models/scratch-v1
```

- `--variant` 加上表里的 6 个名字。`xlarge`、`2xlarge`（检测）照旧报 PML 错误，不能和 `seg-xlarge`、`seg-2xlarge` 混淆。
  报错时列出的可用名字要包括分割的。
- 分割模型的检查：输出正好是 `dets`、`labels`、`masks` 三个；`masks` 是 float32 `[1, Q, M, M]`，Q 和另外两个相同，
  M = R / 4。检测模型多出 `masks`、分割模型缺 `masks` 都报错。
- `model.json`：`task` 为 `segment`，`architecture` 为 `rf-detr-<variant>`，官方权重的默认名字是
  `rf-detr-<variant>-coco`，其它字段和检测一样。最后打印的信息里加上掩膜尺寸。
- 检测的 4 个尺寸行为不变：`python/tests/test_export_rfdetr.py` 现有的用例不改（错误信息里列出的可用名字除外）。
- 新增测试（不装 rfdetr 也能跑）：6 个名字能通过、`xlarge` 仍被拒；`masks` 的形状、类型、Q、M 不对都报错；
  生成的 `ModelMeta` 能通过 `validate()`。
- 新文档 `docs/prepare-models.md`：在 Windows 上怎么把官方权重变成软件能用的模型，检测和分割都写。Max 照着它就能做完，
  不用再问：
  - 软件不能直接读 `.pth` 权重，要先用导出工具转成 `model.onnx` 加 `model.json`。转换要用 Python 和 PyTorch，只在
    转换时用一次：最好在另一台能上网的电脑上转；只有工控机时，用单独的虚拟环境，转完删掉。检测软件本身不需要它们。
  - 从装 Python、建虚拟环境、装 `python[detect]`，到运行导出命令（第一次运行时 rfdetr 自动下载权重）的每一步命令；
    按机器快慢选哪个尺寸。
  - 把输出的整个目录拷到数据目录的 `models\` 下，流程里的 `model_path` 怎么写，用 `oi_cli bench` 怎么测耗时。
  - 官方权重只能用来测试，不能随产品交给客户。
- 导出工具在 Windows 上要能用：中文路径、临时目录和输出目录不在同一个盘、命令行打印中文不乱码也不报错。Antigravity
  手边没有 Windows，用单元测试覆盖能覆盖的，PR 里写明哪些没在 Windows 上试过。

### 3. 抽出共用代码（`agy/027-rfdetr-common`）

- 分割算子和 `detect.rf_detr` 放在同一个插件里（一个插件注册几个算子，`measure_fit` 就是这样），所以共用代码放在
  `plugins/detect_rf_detr/rf_detr_common.h/.cpp`，不放 `plugins/common`。
- 搬过去的有：读参数；读 `model.json` 并检查许可证；创建后端、加载模型；核对 `input`、`dets`、`labels` 的形状；
  选查询（阈值、排序、取前 K 个、去掉空槽位）和换算框。
- 选查询的结果要带上查询号 q，分割算子靠它取掩膜。
- 行为不变：`tests/opencv/test_detect_rf_detr.cpp` 一行不改，全部通过；算子版本号不变。

### 4. 分割算子 `segment.rf_detr`（`agy/027-segment-op`）

骨架：

- 新文件 `plugins/detect_rf_detr/segment_rf_detr_op.cpp`，和 `detect.rf_detr` 一起注册。CMake 链接加
  `opencv_imgproc`。
- `OperatorInfo`：`label` 为“实例分割（RF-DETR-Seg）”，`version` 为 `0.1.0`，`license` 为 `Apache-2.0 AND Zlib`；
  `summary` 写明框、掩膜、轮廓的坐标约定和掩膜的粗细。
- 输入 `image`；输出 `detections`（`std::vector<Detection>`）、`count`（`std::int64_t`）。
- 参数和 `detect.rf_detr` 的 6 个相同（名字、默认值、含义都一样），另外加一个：

  | 参数 | 类型 | 默认 | 说明 |
  |---|---|---|---|
  | `contour_tolerance_px` | double | 2.0 | 轮廓简化的容差，0~50，单位 px，0 表示不简化；只影响轮廓的点数，不影响掩膜。`advanced` |

`init()`：和检测一样，另外要求 `task` 为 `segment`、`architecture` 以 `rf-detr-seg-` 开头；输出正好三个，`masks` 为
`[1, Q, Mh, Mw]`，`Mh`、`Mw` 为正数，Q 和 `dets` 相同。把分割模型给 `detect.rf_detr`，或者反过来，错误信息要说清楚
该用哪个算子。

`run()`：

1. 预处理、推理、选查询、换算框，用第 3 步的共用代码。
2. 对留下的每个结果取第 q 张 M × M 的 logits。同一个查询留下几个类别时，掩膜和轮廓只算一次。
3. **不要把整张图放大再截取**，只算目标所在的那一块：
   - 找出大于 0 的格子的外接范围，四周各扩 1 格，换算到原图并裁到图内。双线性插值只在相邻的 4 个格子之间，
     所以这个范围外面不会有目标像素。
   - 在这个范围里按 `INTER_LINEAR` 的坐标关系插值：原图像素 x 对应格子坐标 (x + 0.5) × Mw / W − 0.5，超出边缘的取边缘
     格子；y 同理。自己写成先横后竖的两遍，下标和权重每行、每列只算一次。不要用 `cv::remap`、`cv::warpAffine`：它们把
     坐标取整到 1/32 格，放大二十多倍以后边缘会错位。
   - 大于 0 为 255，否则为 0；再收紧到目标像素的外接矩形，写进 `mask`、`mask_x`、`mask_y`。
   - 云端用 24 张模拟的 logits 试过，和 rfdetr 整张放大的结果比，2200 万个目标像素里只差 3 个（浮点舍入）。
4. 一个目标像素都没有时，`mask`、`contours` 留空，这个结果照样输出。
5. 轮廓：在 `mask` 上 `cv::findContours(RETR_CCOMP, CHAIN_APPROX_NONE)`，加上 `mask_x`、`mask_y` 就是原图坐标（像素中心为
   整数，和 `Pose2D` 相同）；再用 `cv::approxPolyDP` 按容差简化。
   - 简化后不到 3 个点的，改用没简化的；没简化也不到 3 个点的丢掉（掩膜里还在）。
   - 一条轮廓超过 512 个点时，容差加倍再简化（容差为 0 时从 1 开始），直到不超过，保证界面和记录里的数据量有上限。
6. 每次 `run()` 的掩膜都新分配，下游拿着的上一帧结果不能被改掉。中间缓冲区复用。

测试 `tests/opencv/test_segment_rf_detr.cpp`（假后端，照 `test_detect_rf_detr.cpp` 的写法）：

- 掩膜：几种形状（圆、带孔的圆环、两块分开的、碰到图边的、整张都是、全空、只有一个格子）配几种原图尺寸（比掩膜大
  很多、宽高比不同、比掩膜还小），把结果放回整张图，和测试里 `cv::resize` 整张放大再取大于 0 的比较，不同的像素不超过
  目标像素的 0.01%。
- 轮廓：圆环有两条，按奇偶规则填回去和掩膜基本重合（IoU ≥ 0.98）；坐标加了偏移；不超过 512 个点；容差为 0 时不简化。
- 两个类别落在同一个查询上：两个结果的掩膜相同。
- `init()` 的错误：`task`、`architecture` 不对，缺 `masks`，`masks` 的 Q 或维数不对，参数越界；检测、分割的模型互相给错。
- 第二次 `run()` 之后，第一次拿到的掩膜内容不变；元素个数不对返回 `kInternal`。

本地对比和文档（同一个 PR）：

- 用随机初始化的 Nano 和 Medium（固定随机种子，类别数用默认的 COCO 91 个槽位），按导出工具同样的参数导出，写好
  `model.json`，用 `oi_cli run` 和 rfdetr 的 `predict(图片, threshold=0.0)` 对比至少 5 张自己拍的或合成的 PNG，
  `score_threshold` 也设 0。两边都去掉落在空槽位上的结果。随机模型的得分都很接近，先后可能对调，所以按类别和框配对，
  不比较顺序。要求：个数相同、都能配上，框相差不超过 1 像素，得分相差不超过 1e-3；掩膜 IoU ≥ 0.99，目标不到 1000 像素的
  ≥ 0.97。ONNX Runtime 和 OpenVINO 各跑一遍。对比用的程序和模型放在仓库外。Claude 审查时在云端再跑一遍。
- `oi_cli bench` 测 Release 编译的耗时：Nano、Small、Medium，两种后端，均值和 p95（推理耗时和参数是不是随机的无关）。另外写出后处理用了多久：
  2448 × 2048 的图、10 个约 400 × 400 像素的目标，目标是不超过 10 ms，达不到就写实测值。
- `docs/ARCHITECTURE.md` 加一节“实例分割（segment.rf_detr）”：模型目录、参数、输出、坐标约定、掩膜有多粗、怎么导出、
  权重的状态、实测耗时、一个“分割加判定”的示例流程。

### 5. 画出轮廓（`codex/027-contours`）

- `apps/oi_station/output_json.cpp`：按契约写 `mask` 的 `x`、`y` 和 `contours`。试跑、记录、WebSocket 都用它，不用另外改。
- `oi_cli run` 打印检测结果时，有掩膜的加上掩膜的位置和尺寸、目标像素数、轮廓条数；没有掩膜的输出不变。
- `ui/src/live/overlay.ts`：`Detection` 有轮廓时画轮廓（描边，里面用同一个颜色填 20% 左右的透明度，按奇偶规则，孔不填），
  不再画框；类别和得分写在轮廓最高的点旁边，规则同现在的框。没有轮廓的照旧画框；旧记录没有 `contours` 字段，也照旧画框。
  形状不对的轮廓跳过（坐标个数是奇数、少于 3 个点、有不是数字的）。
- 端口的中文名：`Detection` 在界面上叫“检测框”，改成“检测结果”。
- 测试：`tests/oi_station/test_messages.cpp`（没有掩膜、有掩膜、有孔、坐标取整）；`ui/tests/unit/overlay.spec.ts`；端到端
  用假服务推一件带轮廓的结果，运行画面、试跑面板、记录页各看一处，截图贴在 PR 里（1366×768 和 1920×1080）。
- 性能：一件有 100 个目标、每个 200 个点时，运行画面照样流畅；在 PR 里写出一条 `cycle` 消息有多大、画一次用多久。

### 6. 判定算子 `judge.detections`（`codex/027-judge-detections`）

- 新插件 `plugins/judge_detections/`，只依赖核心，不需要 OpenCV。`label` 为“检测结果判定”，`license` 为 `Apache-2.0`。
- 输入 `image`（只用来核对标定的图像尺寸和 `camera_id`，同 `calib.to_world`）、`detections`；输出 `measurements`。
- 参数：

  | 参数 | 类型 | 默认 | 说明 |
  |---|---|---|---|
  | `classes` | string | 空 | 只算这些类别，英文逗号分隔，去掉两头的空格；空表示全部 |
  | `min_area` | double | 0 | 面积小于它的不算 |
  | `min_count`、`max_count` | int | 0、0 | 个数的下限和上限；默认“一个都不许有”。`max_count` 为 -1 表示不限 |
  | `max_area` | double | 0 | 最大的一个不能超过它；0 表示不判 |
  | `max_total_area` | double | 0 | 面积合计不能超过它；0 表示不判 |
  | `calibration_path` | string | 空 | 标定文件；给了以后面积按 mm² 算，上面几个面积参数也是 mm² |

- 输出三项测量：`count`（单位为空）、`max_area`、`total_area`（单位 `px²` 或 `mm²`）。判定由算子直接给，不套用
  “上下限都是 0 就不判”的约定：`count` 总是判；两个面积参数为 0 时，那一项的判定为 `kUnknown`。不限的上限写正无穷。
  没有目标时个数和面积都是 0。
- 面积：有掩膜时是目标像素的个数；没有掩膜时（`detect.rf_detr` 的结果）是框的面积。
- mm²：把掩膜分成 64 × 64 的小块，每块的像素数乘以块中心处一个像素对应的平面面积（用 `oi::pixelToPlane` 做中心差分）；
  没有掩膜时用框四个角换算后的四边形面积。换算不了时面积为 NaN，三项都判 `FAIL`。
- `max_count` 小于 `min_count` 且不是 -1、面积参数为负时，`init()` 返回 `kInvalidArgument`。
- 测试：个数、面积的边界（正好等于上限算合格）、类别筛选、`min_area`、不限上限、有掩膜和没掩膜、中文类别名、空输入、
  标定（倾斜相机下和解析结果比，误差不超过 0.5%）、图像尺寸或 `camera_id` 和标定不符、换算不了的情况；再用
  `oi::Flow` 跑一个小流程，确认总判定变成 FAIL。
- `docs/ARCHITECTURE.md` 加一节；检查 `docs/io-modbus-tcp.md` 对正无穷的上限说清楚了没有。

全部合并后由 Claude 改 README 里“分割还没做”的说法。

## 不做

- 训练脚本、数据标注（清单上后面两项）；自定义输入分辨率的导出，和训练工具一起做。
- 大图切块、ROI 裁剪后再分割（想分得更细要靠它，需要时另开任务）；批量推理；FP16、INT8；TensorRT。
- 用掩膜测长宽、最小外接矩形、长度等尺寸；掩膜像素经接口传给界面；在界面上改轮廓。
- 除第 1 个 PR 外不改契约文件。发现契约不够用，在 PR 里写出来。
- 提交模型、权重、照片。

## 验收

- [ ] 六个 PR 的 CI 全绿，`python3 tools/check_licenses.py` 通过
- [ ] 第 2 个 PR：`ruff check python tools`、`python3 -m pytest -q python/tests` 通过；PR 里写明用随机参数导出了哪些尺寸
- [ ] 第 3 个 PR：`tests/opencv/test_detect_rf_detr.cpp` 没有改动，全部通过
- [ ] 第 4 个 PR：PR 里有和 rfdetr 的对比结果和耗时
- [ ] 第 5 个 PR：运行画面、试跑、记录页都画出轮廓，有截图
- [ ] 第 6 个 PR：示例流程“分割 → 判定”跑出 NG，运行画面显示 NG
- [ ] （不挡合并）Max 在工控机上装好新版本，按 `docs/prepare-models.md` 准备好官方分割模型，搭一个“分割 → 判定”的
      流程，试跑一张图，看到轮廓和判定，记下耗时

## 待确认

- 无。任务单、分工和第 6 个 PR（判定算子），Max 2026-12-23 在卡片上批准；官方权重由他以后在工控机上跑。

# 016 RF-DETR 检测链路：导出工具和检测算子 detect.rf_detr

- 负责人：antigravity（Max 2026-12-09 在卡片上选定“RF-DETR 检测链路”）
- 分支：先 `agy/016-rfdetr-export`（第 1 部分，Python），合并后再从最新的 `main` 拉 `agy/016-detect-rf-detr`
  （第 2、3 部分，C++）。同一时间只开一个 PR。
- 依赖：契约 PR #50（核心读取 `model.json`，格式版本 2）。**它合并之后**再开始。

## 目标

用 rfdetr 把 RF-DETR 的 N、S、M、L 检测模型导出成 `model.onnx` 加 `model.json`；C++ 算子 `detect.rf_detr`
通过推理后端（目前是 `infer.onnxruntime`）跑这个模型，结果和 rfdetr 的 `predict()` 一致。这是路线图阶段二的第一个
深度学习算子，以后的分割、缺陷算子照它的结构写。

## 权重（先读）

- AGENTS.md 第 10 节：AI 不自己下载模型权重。官方权重由 Max 处理：Max 自己运行一次导出命令（rfdetr 会下载到它的
  缓存目录），或者在对话里明确同意由 Antigravity 运行。
- 来源：rfdetr 1.13 从 `https://repo.roboflow.com/rfdetr/` 下载，例如 Medium 是
  `medium_coco/checkpoint_best_regular.pth`，Large 是 `rf-detr-large-2026.pth`；声明的许可证是 Apache-2.0。
- `dependencies.json` 里这些权重是 **pending**：RF-DETR 论文用 Objects365 预训练，和已排除的 D-FINE O365 权重是同一个
  问题，等 Max 决定。在那之前只用于开发和测试，不随产品发布，也不用来初始化要发布的模型。
- 权重、导出的模型、测试照片都放在仓库外（例如 `~/oi-models/`），不提交。
- 只支持 Apache-2.0 的 nano、small、medium、large。atto、femto、pico、xlarge、2xlarge 是 PML 付费许可，不能用。

## 要做

### 1. 导出工具 `python/oi_tools/export_rfdetr.py`（第一个 PR）

```sh
python3 -m pip install -e "python[detect,dev]"
python3 -m oi_tools.export_rfdetr --variant medium --out ~/oi-models/rf-detr-medium-coco
python3 -m oi_tools.export_rfdetr --variant small --checkpoint best.pth --license Apache-2.0 \
    --out ~/oi-models/parts-v1 [--name parts-v1] [--source "自己标注的 1200 张零件图，2026-12 训练"]
```

- `--variant` 只接受上面 4 个名字，其余报错并说明原因（PML 或不支持）。
- 不给 `--checkpoint` 时用官方 COCO 权重，`license` 写 `Apache-2.0`，`name` 默认 `rf-detr-<variant>-coco`。
  给了 `--checkpoint` 时必须同时给 `--license`（自己训练的模型，许可证由训练的人决定），`name` 默认取检查点的文件名。
- `--out` 目录不存在就创建；里面已有 `model.onnx` 或 `model.json` 时报错退出，不覆盖。
- `rfdetr`、`torch`、`onnx` 只在函数里 `import`，这样没装它们时 `import oi_tools.export_rfdetr` 也能成功（CI 不装）。
- 流程：
  1. 按尺寸构造 `rfdetr.RFDETRNano`、`RFDETRSmall`、`RFDETRMedium` 或 `RFDETRLarge`，有检查点时传
     `pretrain_weights=<路径>`。
  2. 导出到临时目录：`model.export(format="onnx", output_dir=<临时目录>, output_name="model", opset_version=17,
     batch_size=1, dynamic_batch=False)`。临时目录里必须正好有一个 `.onnx` 文件、没有外部数据文件，再移到 `--out`
     下的 `model.onnx`。
  3. 用 `onnx.checker.check_model` 检查；默认域的 opset 必须是 17。输入只有一个 `input`，形状 `[1, 3, R, R]`；
     输出只有 `dets` `[1, Q, 4]` 和 `labels` `[1, Q, C]`，都是 float32，所有维度都是固定值。R 必须等于该尺寸的分辨率
     （384、512、576、704）。
  4. 类别槽位：用 rfdetr 自己的 `rfdetr.utilities.class_names.prediction_labels(model).class_id_to_name`
     （`predict()` 和 rfdetr 的导出元数据都用它），生成长度为 C 的列表，第 i 项是槽位 i 的名字，没有名字的槽位写
     空字符串。映射里有大于等于 C 的槽位号、或者全部为空时报错。官方 COCO 模型的结果应该和
     `tests/data/model_meta/rf-detr-medium-coco.json` 的 `classes` 完全相同（91 项）。
  5. 写 `model.json`（用 `oi_tools.model_meta.ModelMeta`，写完再 `load` 一遍）：`task` 为 `detect`，`architecture`
     为 `rf-detr-<variant>`，`input_width`、`input_height` 为 R，`input_channels` 为 3，`color` 为 `rgb`，
     `resize` 为 `stretch`，`mean`、`std` 取 `model.means`、`model.stds`，`max_detections` 取 rfdetr 后处理的
     `num_select`（`model.model.args.num_select`，这 4 个尺寸都是 300），`onnx_opset` 为 17，`source` 写明 rfdetr 版本、
     官方权重的尺寸或检查点文件名，再接上 `--source` 的内容。
  6. 打印输出目录、输入尺寸、Q、C 和非空类别数。
- 把不依赖 rfdetr 的部分写成纯函数，方便测试：检查尺寸名；槽位映射转列表；检查输入输出的名字、类型和形状
  （参数是普通的列表，不是 onnx 的对象）；生成 `ModelMeta`。

测试 `python/tests/test_export_rfdetr.py`（CI 里没装 rfdetr，这些测试都不能依赖它）：

- 没装 rfdetr 时也能 `import` 这个模块。
- 4 个尺寸能通过；`pico`、`xlarge`、`2xlarge`、`base` 和空字符串报错。
- 槽位：COCO 映射（类别 ID 1~90 有空号）转出来和样例文件的 `classes` 相同；`{0: "cat", 1: "dog"}` 配 3 个槽位得到
  `["cat", "dog", ""]`；槽位号越界、全部为空都报错。
- 输入输出检查：正确的情况；名字不对、多一个输出、有动态维度、`dets` 最后一维不是 4、两个输出的 Q 不同、R 和尺寸
  不符、不是 float32，都报错。
- 生成的 `ModelMeta` 能通过 `validate()`，除 `name`、`source` 外和样例文件相同。
- 命令行：给了 `--checkpoint` 没给 `--license` 时退出码为 2；`--out` 里已有 `model.json` 时报错。

### 2. 检测算子 `detect.rf_detr`（第二个 PR）

骨架：

- 目录 `plugins/detect_rf_detr/`，在 `plugins/CMakeLists.txt` 里放进 `if(OI_WITH_OPENCV)`；
  `oi_add_plugin(detect_rf_detr SOURCES ... LIBS oi::cv_bridge opencv_imgproc)`。编译时不需要 ONNX Runtime，
  后端是运行时从注册表拿的。
- `OperatorInfo`：`version` 为 `0.1.0`，`license` 为 `Apache-2.0 AND Zlib`（和 `measure.caliper` 一样，OpenCV 在
  macOS、Linux 上静态链接，带着 zlib）。`summary` 写明框的坐标约定（见下面的解码第 5 步）。
- 输入 `image`（`Image`）；输出 `detections`（`std::vector<Detection>`）、`count`（`std::int64_t`）。
- 参数：

  | 参数 | 类型 | 默认 | 说明 |
  |---|---|---|---|
  | `model_path` | string | 必填 | `model.onnx` 的路径；名字以 `_path` 结尾，流程按流程文件所在目录解析相对路径 |
  | `backend` | string | `auto` | 传给 `Registry::createBackend` |
  | `score_threshold` | double | 0.5 | 0~1，得分**大于**它才保留，和 rfdetr `predict()` 的默认值、比较方式相同 |
  | `max_detections` | int | 0 | 先取前多少个再按阈值过滤；0 表示用 `model.json` 的值，那里也是 0 时不限制 |

`init()`：

1. 检查参数；在 `model_path` 同一目录读 `model.json`（`oi::loadModelMetaFile`）。要求 `task` 为 `detect`、
   `architecture` 以 `rf-detr-` 开头、`resize` 为 `stretch`。`color` 三种都要支持。
2. 用 `oi::evaluateLicense` 检查 `model.json` 的 `license`，结果是 `kDenied` 时返回 `kPermissionDenied`。
   AGENTS.md 第 1 节第 7 条要求插件如实声明它加载的东西，模型是运行时才知道的，所以在这里查。
3. 没调用过 `setHost`（注册表为空）时返回 `kFailedPrecondition`，说明要在流程里运行。`createBackend(backend)`，
   再 `load(ModelSpec{onnx_path, meta_path})`，`precision`、`device` 用默认值。
4. 核对后端报告的形状：只有一个输入，形状 `[1 或 -1, input_channels, input_height, input_width]`；输出正好是
   `dets` `[1, Q, 4]` 和 `labels` `[1, Q, C]`（按名字找，不要依赖顺序），`C` 等于 `classes` 的长度。不符时返回
   `kInvalidArgument`，写明期望值和实际值。
5. 预先分配输入张量、`outputs`、OpenCV 的中间图像，`run()` 里不再为它们分配内存。

`run()`：

1. 读 `image`：不能为空；深度 U8、U16、F32，通道 1、3、4，其它返回 `kInvalidArgument`。
2. 预处理严格按 `docs/ARCHITECTURE.md` 的“模型元数据 model.json”一节的 4 步（换算到 0~1、通道、`INTER_LINEAR` 拉伸、
   归一化成 NCHW）。注意 U16 是先**整除** 257。
3. `infer()`。
4. 解码，和 rfdetr 的 `PostProcess`（`rfdetr/models/postprocess.py`）一致：
   - 得分是 `labels` 的 sigmoid；把 Q×C 个（查询，类别）组合按得分从高到低排序，得分相同按展平后的下标
     `q * C + c` 从小到大；
   - 取前 K 个（K 见 `max_detections`，不超过 Q×C），再保留得分大于阈值的，最后去掉槽位名为空字符串的；
   - 一个查询可以在多个类别上都留下结果。
   - 可以先按阈值筛选再排序，结果相同，rfdetr 的 `_postprocess_boxes_above_threshold` 就是这么做的。
5. 框：`dets` 是归一化的 (cx, cy, w, h)。先换成 (x1, y1, x2, y2) 并乘以**原图**的宽高，x 裁到 [0, 宽]，y 裁到
   [0, 高]，这和 rfdetr 输出的框相同。再换成 `oi` 的坐标（原点在左上角像素的中心）：`Region` 为 `kRect`，
   `cx = (x1 + x2) / 2 - 0.5`，`cy = (y1 + y2) / 2 - 0.5`，`width = x2 - x1`，`height = y2 - y1`。
6. `Detection` 的 `class_id` 是槽位号，`class_name` 是 `classes[槽位号]`，`confidence` 是得分，`mask` 留空；按第 4 步
   的顺序输出，`count` 是个数。

测试 `tests/opencv/test_detect_rf_detr.cpp`（加在 `tests/CMakeLists.txt` 的 OpenCV 部分）：

- 用假后端，写法参照 `tests/core/test_flow.cpp` 的 `DoubleBackend`：在测试里 `registry.addBackend`，它记下收到的输入，
  返回测试设定的 `dets`、`labels`。用 `PluginLoader` 加载插件，`create` 后先 `setHost` 再 `init`。
- 模型目录建在名字带中文的临时目录里，`model.json` 由测试写出，`model.onnx` 是空文件（假后端不读）。
- 预处理：用不缩放的小图核对每个元素：
  - BGR 到 RGB，除以 255，减均值除方差，NCHW 的排列；
  - U16 的 65535 变成 1.0，257×k+256 和 257×k 结果相同；
  - F32 原样；1 通道给 3 通道模型复制 3 份；4 通道去掉第 4 个；3 通道给 `gray` 模型；`bgr` 模型不换通道。
  - 再加一个缩放的例子，和测试里自己用 `cv::resize` 算的结果比较。
- 解码：用手写的 logits 核对：取前 K 个、得分相同按下标、阈值是严格大于、空槽位不报告、一个查询多个类别、
  框的换算和裁剪、`max_detections` 参数覆盖 `model.json`、`count`。
- `init()` 的错误：缺 `model_path`；`model.json` 不存在（`kNotFound`）；`task` 不是 `detect`；`architecture` 不对；
  许可证被拒（例如 `AGPL-3.0-only`）；没有 `setHost`；后端名字不存在；输入形状和 `model.json` 不符；`C` 和
  `classes` 的长度不同；多一个输出；`score_threshold` 超出 0~1。
- `run()` 的错误：空图、不支持的深度和通道数。
- 同一个实例连续运行两次，结果相同。

### 3. 本地对比和文档（和第 2 部分同一个 PR）

- Max 处理好官方权重后，用第 1 部分导出 medium（有时间再导出 nano），打开 `OI_WITH_ONNXRUNTIME`，用 `oi_cli run`
  和 rfdetr 的 `model.predict(图片, threshold=0.5)` 对比至少 3 张自己拍的 PNG 照片（PNG 避免两边 JPEG 解码不同，
  照片不提交）。rfdetr 结果里落在空槽位上的先去掉。要求：个数和类别相同，框的四条边相差不超过 1 像素（比较时把
  我们的中心加回 0.5），得分相差不超过 1e-3。
- 用 `oi_cli bench` 测 Release 编译的耗时（Mac 的 CPU），和对比结果一起写进 PR 描述。
- `docs/ARCHITECTURE.md` 加一节 `detect.rf_detr`：模型目录、参数、输出、框的坐标约定、怎么导出模型、权重的许可证状态。

## 不做

- 分割（RF-DETR-Seg 的 `masks` 输出）、关键点、TensorRT 和 OpenVINO 后端、批量推理、ROI 裁剪和分块、按类别过滤、
  每个类别单独的阈值、把后端选项（`ModelSpec::options`）做成参数、训练脚本。
- 契约文件（AGENTS.md 第 3 节）一律不改，包括 `model.json` 的格式。发现契约不够用，在 PR 里写出来。
- 下载或提交模型、权重、照片。

## 验收

- [ ] 第一个 PR：`ruff check python tools`、`python3 -m pytest -q python/tests` 通过；PR 描述写明本地导出了哪些尺寸，
      以及 `onnx.checker` 和 `ModelMeta.load` 的结果
- [ ] 第二个 PR：Mac 上 `cmake --preset dev-opencv -DOI_WITH_ONNXRUNTIME=ON`、编译、`ctest` 通过
- [ ] 两个 PR 的 CI 都全绿，`python3 tools/check_licenses.py` 通过
- [ ] 第二个 PR 的描述里有和 rfdetr 的对比结果和耗时

## 待确认

- RF-DETR 官方权重能不能随产品发布（`dependencies.json` 里是 pending），由 Max 决定，不影响这个任务的开发和测试。

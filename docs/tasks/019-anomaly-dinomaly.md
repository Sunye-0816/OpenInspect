# 019 缺陷检测：Dinomaly 训练导出工具和缺陷算子 anomaly.dinomaly

- 负责人：antigravity，Claude 审查（Max 2026-12-10 先在卡片上选“缺陷检测 Dinomaly”作为 018 之后的任务，
  再在本任务单的卡片上选“批准，交给 Antigravity”）
- 分支：分三个 PR，按顺序做，同一时间只开一个：
  1. `agy/019-dinomaly-train`：Python 训练和导出工具；
  2. `agy/019-model-input`：把模型输入的预处理从 `detect.rf_detr` 抽到 `plugins/common`；
  3. `agy/019-anomaly-dinomaly`：C++ 缺陷算子、本地对比和文档。
- 依赖：契约 PR #68（登记 onnxscript）。**它合并之后**再开始第 1 个 PR。

## 目标

只用良品图训练缺陷检测模型：用 anomalib 2.9 的 Dinomaly 训练，导出成 `model.onnx` 加 `model.json`；C++ 算子
`anomaly.dinomaly` 通过推理后端跑这个模型，输出图像级异常分数和热力图，按阈值给出 PASS/FAIL 并进入总判定，
分数和 PyTorch 的结果一致。这是路线图阶段二的缺陷检测，适合缺陷样本很少的产线。

## 权重、数据和许可证（先读）

- 编码器是带寄存器的 DINOv2（ViT-S/B/L，patch 14）。anomalib 通过 timm 从 Hugging Face 下载，例如
  `timm/vit_small_patch14_reg4_dinov2.lvd142m`（S 约 88 MB），许可证 Apache-2.0，登记表里是 approved。第一次训练时
  timm 自动下载到 Hugging Face 缓存。AGENTS.md 第 10 节要求 AI 不自己下载权重：Max 2026-12-10 批准本任务单时
  同意 Antigravity 在 Mac 上让 timm 下载 S、B 两个（L 不下载）。权重、训练出的模型都放在仓库外（例如
  `~/oi-models/`），不提交。
- 训练出的模型包含 DINOv2 的权重，`model.json` 的 `license` 写 `Apache-2.0`，`source` 写明编码器和训练数据。
- 训练图片只能用有权使用的：客户的产品图、自己拍的、自己合成的。MVTec AD 等公开数据集（登记表里是 excluded，
  CC-BY-NC-SA-4.0）只能用来评估，不能用来训练随产品发布的模型，不提交，要用时由 Max 自己下载。
- anomalib 和 PyTorch 只装在训练机器上；工控机上只跑导出的 ONNX。

## 调研结论（anomalib 2.9.0，2026-12-07 发布）

- 导出：`model.to_onnx(目录, input_size=(H, W), opset_version=...)`，内部是 `torch.onnx.export(dynamo=True)`，
  要装 onnxscript（旧导出方式 2.7.0 起已删除）。`opset_version` 默认是 14，比 AGENTS.md 要求的 17 低，必须自己传。
- 导出的图里包含预处理（缩放、ImageNet 归一化）和后处理（归一化、阈值）：
  - 输入 `input`：float32 `[N, 3, H, W]`，RGB，值在 0~1；给了 `input_size` 时只有批大小是动态的。
  - 输出按这个顺序：`pred_score` `[N]`、`pred_label` `[N]`（bool）、`anomaly_map` `[N, 1, h, w]`、`pred_mask`
    `[N, 1, h, w]`（bool）。`h × w` 是预处理之后的尺寸。
- 分数的归一化（`PostProcessor`）：`(s - θ) / (max - min) + 0.5`，再裁到 0~1。θ 是在验证集上按 F1 自动选的阈值，
  `min`、`max` 是验证集上原始分数的范围。所以归一化之后 **0.5 就是阈值**，`pred_label` 是“分数大于 0.5”。热力图按
  像素级的阈值做同样的归一化。验证集里没有缺陷图时，θ 取良品图里最高的原始分数，验证集的良品图都不超过 0.5。
- Dinomaly 的默认预处理是缩放到 448 再中心裁剪 392：**图像四边各 1/16 不检测**，边上的缺陷会漏掉；而且训练时缩放
  带抗锯齿，导出时去掉了抗锯齿，两边不一致。本任务的工具换成“直接拉伸到 S × S，不裁剪，不抗锯齿”。
- 算力：ViT-B/14 的编码器在 518 × 518 输入时约 117.5 GMACs（[模型卡](https://huggingface.co/timm/vit_base_patch14_reg4_dinov2.lvd142m)），
  392 输入时 token 数约为它的 57%，再加上 8 层解码器，CPU 上一张图可能要几百毫秒；S 的计算量约为 B 的四分之一。
  两种都要实测。

因此 `model.json` 的格式（版本 2）不用改，Dinomaly 模型这样写：

```json
{
  "name": "dinomaly-small-<产品名>",
  "task": "anomaly",
  "architecture": "dinomaly-small",
  "license": "Apache-2.0",
  "source": "anomalib 2.9.0 Dinomaly; encoder timm/vit_small_patch14_reg4_dinov2.lvd142m (Apache-2.0); trained on <数据说明>",
  "input_width": 392,
  "input_height": 392,
  "input_channels": 3,
  "color": "rgb",
  "resize": "stretch",
  "mean": [0.0, 0.0, 0.0],
  "std": [1.0, 1.0, 1.0],
  "classes": [],
  "max_detections": 0,
  "onnx_opset": 17,
  "schema_version": 2
}
```

`mean` 全 0、`std` 全 1：ImageNet 归一化已经在图里了，C++ 只把像素换算到 0~1，不能再归一化一次。

## 要做

### 1. 训练和导出工具 `python/oi_tools/train_dinomaly.py`（第一个 PR）

- `python/pyproject.toml` 的 `anomaly` 可选依赖改成
  `["anomalib[cpu]>=2.9,<3; python_version >= '3.11'", "onnx>=1.16", "onnxscript"]`。anomalib 2.9 要 Python 3.11 以上，
  在 Mac 上另建一个 3.11 以上的虚拟环境（不在仓库里）。有 NVIDIA 显卡的训练机按 anomalib 的说明换成 `cu126` 等可选依赖。
- 命令行：

  ```
  python3 -m oi_tools.train_dinomaly --good <良品目录> --out <输出目录>
      [--defect <缺陷目录>] [--encoder small|base|large] [--size 392] [--max-steps 5000]
      [--batch-size 8] [--val-ratio 0.2] [--seed 0] [--context-recentering]
      [--name <模型名>] [--license Apache-2.0] [--source <说明>] [--device auto|cpu|mps|cuda]
  ```

  - `--encoder` 对应 timm 的 `vit_{small,base,large}_patch14_reg4_dinov2`，默认 small；`architecture` 写
    `dinomaly-<encoder>`。
  - `--size` 是正方形输入的边长，必须是 14 的倍数，范围 112~1008，默认 392。
  - `--context-recentering` 打开 anomalib 的 `use_context_recentering`（Dinomaly2 的 Context-Aware Recentering），默认关。
  - `--license` 默认 `Apache-2.0`，要能通过 `oi_tools.model_meta` 的检查；`--source` 写进 `model.json`，不给时按上面的
    例子自动生成（训练数据写目录名）。
- 读图片（目录不递归，扩展名不分大小写：`.png`、`.jpg`、`.jpeg`、`.bmp`、`.pgm`、`.ppm`，按文件名排序；中文路径要能用），
  再按 `docs/ARCHITECTURE.md`“模型元数据 model.json”的预处理约定换算，保证训练时模型看到的输入和 C++ 算子的预处理
  结果一致：
  - U8 除以 255；U16 先整除 257 再除以 255；1 通道复制成 3 通道；4 通道去掉第 4 个；排成 RGB。
  - 先转成浮点，再双线性拉伸到 S × S：像素中心对齐、不抗锯齿（PyTorch 的 `align_corners=False, antialias=False`，
    等同 OpenCV 的 `INTER_LINEAR`）。
  - 这一步写成独立的纯函数，单元测试直接测。可以把结果存成 S × S 的 8 位 PNG 放进临时目录，交给 anomalib 的
    `Folder` 数据模块（取整误差最多 0.5/255，可以忽略），也可以自己写 Dataset，二选一。
- 模型的 `pre_processor` 换成 `Resize((S, S), antialias=False)` 加 ImageNet 的 `Normalize`，不要 `CenterCrop`。
  `post_processor` 用默认的。
- 数据划分：良品图按 `--val-ratio`（用 `--seed` 固定）分出验证集，其余全部训练；`--defect` 的图只放进验证集。
  没有缺陷图时打印警告：阈值会取验证集良品里的最高分，建议放几张缺陷图。良品图少于 10 张时报错退出。
- 训练：`Engine(max_steps=..., accelerator=...)`，`--device auto` 时有 CUDA 用 CUDA，Mac 上有 MPS 用 MPS，否则 CPU。
  MPS 上遇到不支持的算子时，说明里写清楚要设 `PYTORCH_ENABLE_MPS_FALLBACK=1`。
- 导出：`to_onnx(..., input_size=(S, S), opset_version=17)`；opset 17 转不出来时用 18，写进 `model.json` 的 `onnx_opset`。
  把 `model.onnx` 放到 `--out` 目录下，再用 `oi_tools.model_meta.ModelMeta` 写 `model.json`（写之前先 `validate`）。
- 检查导出的模型（`onnx.checker`，只读结构，不跑推理）：只有一个输入 `input`，形状 `[批, 3, S, S]`（批是 1 或动态）；
  输出里有 `pred_score`（一维）和 `anomaly_map`（`[批, 1, S, S]`）。不符合时报错退出，不留下 `model.json`。
- 在 `--out` 目录写 `train_report.json`：anomalib、torch 版本，编码器，S，步数，训练、验证的良品张数，缺陷张数，训练用时，
  后处理里的原始阈值和 `min`、`max`，验证集每张图的归一化分数；有缺陷图时再写图像级的 AUROC 和 F1。
- 单元测试 `python/tests/test_train_dinomaly.py`，不装 anomalib 也能跑（anomalib、torch、onnx 都在函数里按需导入，
  照 `export_rfdetr.py` 的写法）：
  - 参数检查：`--size` 不是 14 的倍数或超出范围、未知的 `--encoder`、目录不存在或里面没有图片、良品不到 10 张；
  - 列图片：扩展名、大小写、不递归、排序、中文文件名；
  - 预处理纯函数：U8、U16（65535 → 1.0，257k 和 257k+256 相同）、1 通道、4 通道、通道顺序，再加一个缩放的例子，
    和手算的双线性结果比较；
  - `model.json` 的内容：`task`、`architecture`、`mean`、`std`、`classes`、`onnx_opset`、默认的 `source`；
  - 检查导出模型的函数：用纯 Python 的输入输出描述（照 `export_rfdetr.py` 的 `TensorSpec`）测通过和各种不通过的情况。
- PR 描述写明：Mac 上训练了哪个编码器、多少步、用了多久（MPS 还是 CPU），导出的 opset，`onnx.checker` 和
  `ModelMeta.load` 的结果，`train_report.json` 里的分数分布。

### 2. 预处理抽到公共代码（第二个 PR）

- 把 `detect.rf_detr` 里按 `model.json` 做预处理的代码（换算到 0~1、通道、`INTER_LINEAR` 拉伸、归一化、排成 NCHW、
  预先分配的中间图像）原样搬到 `plugins/common`：头文件 `oi/model_input.h`，CMake 目标 `oi::model_input`（链接
  `oi::cv_bridge` 和 `opencv_imgproc`），在 `OI_WITH_OPENCV` 下编译。接口自己定，要求 `init` 时按 `ModelMeta` 预先
  分配，`run` 时不再分配内存。
- `detect.rf_detr` 改用它，行为不变，版本号不变；`tests/opencv/test_detect_rf_detr.cpp` 一行不改，全部通过。
- 新代码里有 rf_detr 测试没覆盖到的分支时，在 `tests/opencv/` 加针对 `oi::model_input` 的测试。
- 改 `AGENTS.md` 第 4 节的 `plugins/common` 说明是契约改动，不在这里做：在 PR 描述里写出来，由 Claude 下次开契约 PR
  时顺手补上。`docs/ARCHITECTURE.md` 里提到预处理的地方可以加一句“代码在 `oi/model_input.h`”。

### 3. 缺陷算子 `anomaly.dinomaly`（第三个 PR）

骨架：

- 目录 `plugins/anomaly_dinomaly/`，放进 `plugins/CMakeLists.txt` 的 `if(OI_WITH_OPENCV)`；
  `oi_add_plugin(anomaly_dinomaly SOURCES ... LIBS oi::model_input oi::cv_bridge opencv_imgproc)`。编译时不需要 ONNX Runtime。
- `OperatorInfo`：`version` 为 `0.1.0`，`license` 为 `Apache-2.0 AND Zlib`（同 `detect.rf_detr`）。`summary` 写明
  分数和热力图的含义（见下面 `run()` 第 3、4 步）。
- 输入 `image`（`Image`）；输出 `result`（`AnomalyResult`）、`score`（`double`，给 `oi_cli bench` 统计和 PLC 输出用）、
  `measurements`（`std::vector<Measurement>`，进总判定）。
- 参数：

  | 参数 | 类型 | 默认 | 说明 |
  |---|---|---|---|
  | `model_path` | string | 必填 | `model.onnx` 的路径；流程按流程文件所在目录解析相对路径 |
  | `backend` | string | `auto` | 传给 `Registry::createBackend` |
  | `threshold` | double | 0.5 | 范围 (0, 1]，归一化分数**大于**它判 FAIL，和 anomalib 的 `pred_label` 相同；调大更宽松。不允许 0：`Measurement` 约定上下限都是 0 表示不判定 |

`init()`：

1. 检查参数；在 `model_path` 同一目录读 `model.json`。要求 `task` 为 `anomaly`、`architecture` 以 `dinomaly-` 开头、
   `resize` 为 `stretch`。
2. 用 `oi::evaluateLicense` 检查 `model.json` 的 `license`，结果是 `kDenied` 时返回 `kPermissionDenied`。
3. 没调用过 `setHost` 时返回 `kFailedPrecondition`；`createBackend(backend)`，再 `load(ModelSpec{onnx_path, meta_path})`。
4. 核对后端报告的形状：只有一个输入，形状 `[1 或 -1, input_channels, input_height, input_width]`；输出里按名字找
   `pred_score`（形状 `[1 或 -1]`）和 `anomaly_map`（形状 `[1 或 -1, 1, h, w]`，`h`、`w` 为正数或 -1），找不到或形状
   不对时返回 `kInvalidArgument`，写明实际有哪些输出。其它输出（`pred_label`、`pred_mask`）不用，忽略。
5. 预先分配输入张量和 `outputs`。

`run()`：

1. 读 `image`，用 `oi::model_input` 预处理（图像要求和 `detect.rf_detr` 相同），`infer()`。
2. 核对输出的元素个数：`pred_score` 1 个，`anomaly_map` 等于 `h × w`（动态维度按实际 shape）。不符返回 `kInternal`。
3. 分数 `score = pred_score[0]`，0~1，0.5 是训练时定的阈值。分数或热力图里有 NaN、无穷大时返回 `kInternal`
   （模型坏了，不能判 PASS）。
4. 热力图：`AnomalyResult::heatmap` 是 `h × w` 的 F32 单通道图，值 0~1，0.5 是像素级的阈值。它覆盖整张输入图
   （拉伸关系）：热力图的像素 (u, v) 对应输入图的 ((u + 0.5) × W / w − 0.5, (v + 0.5) × H / h − 0.5)。
   **上一次 `run()` 输出的热力图不能被下一次改掉**（下游可能还拿着）：每次新分配，或者上一张已经没人引用时再复用。
5. `measurements` 只有一项：`name` 为 `anomaly_score`，`value` 为分数，`unit` 为空字符串，`lower` 为 0，`upper` 为
   `threshold`；分数大于 `threshold` 为 `kFail`，否则为 `kPass`（等于阈值算 PASS）。
6. `score` 输出同一个分数（`double`）。

测试 `tests/opencv/test_anomaly_dinomaly.cpp`（照 `test_detect_rf_detr.cpp` 的写法：假后端、中文临时目录、
测试写出 `model.json`、`model.onnx` 是空文件）：

- 预处理：不缩放的小图，核对假后端收到的输入是 RGB、0~1、没有再减均值除方差；再加一个缩放的例子。
- 输出：分数、热力图的尺寸和内容、`measurements` 的各个字段；分数等于阈值为 PASS，稍大为 FAIL；改 `threshold`
  参数判定跟着变；输出顺序打乱、多出 `pred_label`、`pred_mask` 时照样按名字找到。
- 第一次 `run()` 拿到的热力图，在第二次 `run()`（假后端返回不同的值）之后内容不变。
- `init()` 的错误：缺 `model_path`；`model.json` 不存在；`task` 不是 `anomaly`；`architecture` 不对；许可证被拒；
  没有 `setHost`；后端名字不存在；输入形状和 `model.json` 不符；缺 `pred_score` 或 `anomaly_map`；`anomaly_map`
  不是 4 维或第 2 维不是 1；`threshold` 为 0 或大于 1。
- `run()` 的错误：空图、不支持的深度；分数是 NaN；热力图里有无穷大；元素个数不对。
- 同一个实例连续运行两次，结果相同。

### 4. 本地对比和文档（和第 3 部分同一个 PR）

- 用第 1 部分在 Mac 上训练并导出 small（有时间再导出 base）。图片用自己合成的纹理图和缺陷图（Max 2026-12-10 定
  先用合成图；合成脚本和图片都不提交）；Max 以后提供真实产品图时再补一轮。
- 一致性：打开 `OI_WITH_ONNXRUNTIME`，用 `oi_cli run` 跑至少 10 张图（良品和缺陷都有），和 Python 里同一个模型
  在 CPU 上的结果比较。Python 这边要用第 1 部分的预处理纯函数（浮点，不经过 8 位取整）直接调用模型的 `forward`。
  要求：分数相差不超过 2e-3，热力图逐像素相差的最大值不超过 1e-2。
- 用 `oi_cli bench` 测 Release 编译的耗时（Mac 的 CPU）：small 和 base 各一行，均值和 p95。
- 有缺陷图时，用 `oi_cli` 得到的分数算图像级 AUROC，和 `train_report.json` 里 Python 算的比较。
- 结果写进 PR 描述。`docs/ARCHITECTURE.md` 加一节“缺陷检测（anomaly.dinomaly）”：怎么训练和导出、`model.json`
  怎么写、参数、输出、分数和热力图的含义、阈值怎么调、实测耗时；示例流程写在文档里（CTest 里没有模型，不加 CTest）。

## 不做

- 大图切块、ROI 和跟随定位、缺陷区域提取（连通域、面积）、一个模型管多种产品、增量训练、训练界面。
- anomalib 的其它模型（PatchCore 等）、OpenVINO 和 TensorRT 后端、批量推理、FP16/INT8。
- `oi_cli bench` 统计 `AnomalyResult`（`score` 输出已经能统计）。
- 契约文件（AGENTS.md 第 3 节）除契约 PR #68 外一律不改，包括 `model.json` 的格式和 `oi/types.h` 的 `AnomalyResult`。
  发现契约不够用，在 PR 里写出来。
- 下载或提交模型、权重、数据集、照片（DINOv2 权重的下载见“权重、数据和许可证”）。

## 验收

- [ ] 第一个 PR：`ruff check python tools`、`python3 -m pytest -q python/tests` 通过；PR 描述里有 Mac 上的训练、导出结果
- [ ] 第二个 PR：`tests/opencv/test_detect_rf_detr.cpp` 没有改动并全部通过；Mac 上 `ctest --preset dev-opencv` 通过
- [ ] 第三个 PR：Mac 上 `cmake --preset dev-opencv -DOI_WITH_ONNXRUNTIME=ON`、编译、`ctest` 通过；PR 描述里有一致性对比
      和耗时
- [ ] 三个 PR 的 CI 都全绿，`python3 tools/check_licenses.py` 通过

## 待确认

- 负责人：Max 2026-12-10 在卡片上选“批准，交给 Antigravity”，Claude 审查。
- DINOv2 权重：同一张卡片上同意 Antigravity 在 Mac 上让 timm 下载 S、B 两个（Apache-2.0，已批准，不提交）。
- 本地对比的图片：先用合成图，见第 4 部分。

# 准备模型：下载、转换、放到工控机上用

本指南说明怎么把 `.pth` 权重变成软件能用的模型、怎么把模型拿到工控机、在流程里选用、测耗时。都在 OpenInspect 界面的“模型”页和“流程”页里
点，只有测耗时要用命令行。用自己的图片训练模型，看 [train-models.md](train-models.md)。

> **重要（许可证限制）**：RF-DETR 官方预训练 COCO 权重（检测与分割均含 Objects365 预训练）**仅用于开发、效果测试和速度评估，严禁随产品交付给
> 客户，也不得用于初始化随产品发布的模型**。用它转出的模型在界面里标着“仅测试”。交付给客户的产线模型必须用自己的图片训练。

## 1. 在哪台电脑上做

- 软件**不能直接读 `.pth` 权重文件**，要先转换成一个模型：`model.onnx` 和 `model.json` 两个文件。
- 下载权重、转换、训练在装了训练环境的电脑（训练电脑）上做，怎么装见 [train-models.md](train-models.md) 第 2 节。
- 产线工控机不用装训练环境，只要导入做好的模型。

## 2. 按机器性能选择模型尺寸

软件只支持 Apache-2.0 许可的尺寸：

- **目标检测**（算子 `detect.rf_detr`）：`nano`、`small`、`medium`、`large`。检测的 `atto`、`femto`、`pico`、`xlarge`、`2xlarge` 是付费的 PML 许可，不能用。
- **实例分割**（算子 `segment.rf_detr`）：`seg-nano`、`seg-small`、`seg-medium`、`seg-large`、`seg-xlarge`、`seg-2xlarge`。

> 下面表格里的参考耗时基于 Mac M2 CPU（仅算推理，不含采图和后处理），仅作尺寸大小和速度量级参考；工控机 x86 CPU 或 Intel 显卡的实际耗时请以第 5 节的 `oi_cli bench` 实测为准。
>
> **显卡加速说明**：**NVIDIA 显卡**（GTX 16、RTX 20 系列或更新）在“模型”页的“显卡加速”里打开，流程不用改，见 [用 NVIDIA 显卡加速](gpu-acceleration.md)。**Intel 显卡**通过 OpenVINO 后端，将设备参数 `device` 设为 `gpu`。ONNX Runtime 后端仅使用 CPU。

### 目标检测尺寸

| 尺寸 | 输入尺寸 | 参考耗时（M2 CPU） | 选用建议 |
|---|---:|---:|---|
| `nano` | `384 × 384` | 约 111 ms | 纯 CPU 工控机、节拍紧张时首选 |
| `small` | `512 × 512` | 介于 `nano` 与 `medium` 之间 | 纯 CPU 性能较好、需要更细小目标时 |
| `medium` | `576 × 576` | 约 274 ms | 高性能 CPU 或 Intel 显卡测试精度与速度平衡 |
| `large` | `704 × 704` | 更慢 | 仅建议高算力 CPU 或 Intel 显卡测试 |

### 实例分割尺寸

| 尺寸 | 输入尺寸 | 掩膜格子（`R / 4`） | 查询数 `Q` | 参考耗时（M2 CPU） | 选用建议 |
|---|---:|---:|---:|---:|---|
| `seg-nano` | `312 × 312` | `78 × 78` | 100 | 约 170 ms | **纯 CPU 工控机首选**（200 ms 节拍内只能选它，给采图留的时间不到 30 ms，很紧） |
| `seg-small` | `384 × 384` | `96 × 96` | 100 | 约 237 ms | 节拍允许，或 CPU / Intel 显卡较快时选用 |
| `seg-medium` | `432 × 432` | `108 × 108` | 200 | 约 330 ms | 需要更细轮廓、且 CPU 或 Intel 显卡算力够用时 |
| `seg-large` | `504 × 504` | `126 × 126` | 200 | 约 470 ms（估） | 高性能 CPU 或 Intel 显卡 |
| `seg-xlarge` | `624 × 624` | `156 × 156` | 300 | 约 830 ms（估） | 建议配合 Intel 显卡使用 |
| `seg-2xlarge` | `768 × 768` | `192 × 192` | 300 | 约 1500 ms（估） | 建议配合 Intel 显卡使用 |

> 耗时：`seg-nano`、`seg-small`、`seg-medium` 是 ONNX Runtime 后端的实测均值，标“（估）”的三个是按云端 CPU 上的倍数推算的，没有在 M2 上测过。
>
> 说明：分割输出的掩膜分辨率为 `R / 4`。例如 500 万像素图像（`2448 × 2048`）用 `seg-medium` 时，1 个掩膜格子约合 `23 × 19` 个原图像素；轮廓适合定位、看形状和估算面积，不能代替卡尺/找线找圆做精密尺寸测量。

## 3. 得到模型

训练电脑上打开“模型”页（工程师或管理员登录）。转换和训练一样占机器，检测在运行时不能做，先点“停止运行”。

### 3.1 自己训练的模型

用界面训练的，训练完已经在模型库里，不用转换，直接看第 4 节。

### 3.2 下载官方权重，先看看效果和速度

不用训练就能先看看 RF-DETR 在工控机上跑多快。官方权重认的是 COCO 的 80 种日常物品，不认识零件上的缺陷，所以测速度最有用。

1. 打开“权重和转换”，在要的尺寸那一行点“下载”，勾上“我知道它不能交付给客户，也不能用来训练要交付的模型”，再点“下载”。
2. 下好以后点同一行的“转换”，起个名字，再勾一次那句话，点“开始转换”。转换大约要几分钟，好了自动进模型库，带着“仅测试”标记。

连不上网时点“从文件导入”，对话框里有下载地址，在别的电脑上下好文件拷过来选。软件会核对校验值，不是这个文件就不收。

### 3.3 转换自己的 `.pth`

用别的方法训练出 RF-DETR 检查点时才需要：

1. 在“权重和转换”页点“转换自己的 .pth”，选文件（不超过 2 GB）。
2. 选训练时用的尺寸，填许可证（例如 `Apache-2.0`）和来源（谁、什么时候、用什么图片训练的），起个名字，点“开始转换”。

为了安全，`.pth` 里除了模型参数还有别的东西时不读。选的是官方权重时软件认得出来，要勾上那句“不能交付”才转换。

## 4. 放到工控机，在流程里选用

### 4.1 拿到工控机

1. 训练电脑的模型库里点开模型，点“下载”，浏览器存下 `model.onnx`、`model.json`，训练出的模型还有 `train_report.json`，文件名前面带着模型的名字。
2. 拷到工控机，用工程师或管理员账号登录工控机的界面，在“模型”页点“导入模型”，把几个文件一起选上，起个名字，点“导入”。

软件会检查文件对不对，不对会说原因。还有流程在用的模型不能删。

### 4.2 在流程里选用

1. 点击顶栏的 **“流程”**，在左上角 **“工位”** 下拉框选中要配置的工位。
2. 点击工具栏的 **“编辑”**（如果该工位还没有流程文件，点 **“新建流程”**）。
3. 在左侧算子列表里（可在 **“搜索算子”** 框中筛选）找到算子，拖进画布，或点一下加到画布中间：
   - 目标检测：**“检测”** 分组下的 **“目标检测（RF-DETR）”**。
   - 实例分割：**“分割”** 分组下的 **“实例分割（RF-DETR-Seg）”**。
   - 缺陷检测：**“缺陷”** 分组下的 **“缺陷检测（Dinomaly）”**。
4. 从输入节点的 **“图像”** 输出端口拖线连到该节点的 **“图像”** 输入端口；要在运行画面看到结果，点该节点输出端口上的 **“输出”** 按钮，
   把检测结果和个数设为流程输出。
5. 点击画布上刚加入的节点，在右侧参数面板里设置参数：
   - **“模型文件”**：在下面的下拉框 **“从模型库选…”** 里选模型。只列出任务对得上的模型，选了“仅测试”的会提醒。
   - 模型有建议阈值时，点 **“填进去”**；没有时先用默认的，按试跑效果调。
   - **“推理后端”**、**“设备”**、**“精度”** 等收在面板底部的 **“更多参数”** 里，一般不用改。
6. 试跑并保存：
   - 如果工位正在运行，先点顶栏的 **“停止运行”**（运行中不允许试跑和保存，避免与产线抢 CPU 和显卡）。
   - 点编辑工具栏的 **“试跑面板”**，点 **“上传样图…”**（或直接把图片拖到面板上），选中上传的样图后点 **“试跑”**（也可勾选 **“改了就试跑”**）。
   - 检测结果与节点耗时符合预期后，点工具栏的 **“保存”**（或按 `Ctrl+S`），再点 **“完成”** 退出编辑并释放锁。

## 5. 用 `oi_cli` 测耗时

试跑面板能看到单张图的耗时。要测稳定耗时（跑很多遍，看平均和最慢的），用命令行。流程文件可以用界面里保存的，也可以用附录 A.6 的例子。

在工控机打开 PowerShell（如程序目录不是默认位置，把下面的 `C:\Program Files\OpenInspect` 换成实际安装目录）。如需控制台正常显示中文输出，先执行 `chcp 65001`。

### 5.1 查看已装插件与推理后端

```powershell
chcp 65001
& "C:\Program Files\OpenInspect\bin\oi_cli.exe" "C:\Program Files\OpenInspect\bin\plugins"
```

确认输出里能看到 `detect.rf_detr`（或 `segment.rf_detr`），以及可用的推理后端（`infer.openvino`、`infer.onnxruntime`）。

### 5.2 单张图试跑检查结果

```powershell
& "C:\Program Files\OpenInspect\bin\oi_cli.exe" run `
  "C:\ProgramData\OpenInspect\flows\bench_detect.json" `
  "D:\test_images\sample.png" `
  --plugins "C:\Program Files\OpenInspect\bin\plugins"
```

确认能正常加载模型并输出检测结果与耗时，无报错。

### 5.3 用 `oi_cli bench` 测稳定耗时

传入一张图片或一个图片目录，`--warmup` 预热几次（排除首次加载和编译抖动），`--repeat` 重复运行多次统计均值、`p50`、`p95` 和最大值：

```powershell
& "C:\Program Files\OpenInspect\bin\oi_cli.exe" bench `
  "C:\ProgramData\OpenInspect\flows\bench_detect.json" `
  "D:\test_images\sample.png" `
  --plugins "C:\Program Files\OpenInspect\bin\plugins" `
  --warmup 3 --repeat 20
```

如需把逐次结果导出成 CSV（可直接用 Excel 打开）做进一步对比，加上 `--csv D:\bench_result.csv`：

```powershell
& "C:\Program Files\OpenInspect\bin\oi_cli.exe" bench `
  "C:\ProgramData\OpenInspect\flows\bench_segment.json" `
  "D:\test_images" `
  --plugins "C:\Program Files\OpenInspect\bin\plugins" `
  --warmup 3 --repeat 20 --csv D:\bench_seg.csv
```

解读耗时时注意两点：

1. `oi_cli bench` 统计的是**流程本身（预处理 + 推理 + 后处理）**的耗时，不含预热和从磁盘读图。
2. 产线实际节拍还要加上相机采图与网络传输时间；例如目标节拍为 200 ms 时，建议模型流程的 `p95` 耗时留出足够余量。

## 附录 A：用命令行转换

没装训练环境、或者要在 Mac 和 Linux 上转换时用。**推荐在另一台能上网的电脑上做**，把输出的整个模型目录拿到工控机。只有工控机时，
做完按 A.7 清理。

以下步骤在普通用户权限的 PowerShell 中执行即可（不需要管理员权限）。

### A.1 安装 Python 3.12（64 位）

如果机器尚未安装 Python 3.10~3.12（推荐 **Python 3.12 64 位**）：

- 从官网 [python.org](https://www.python.org/downloads/windows/) 下载 **Windows installer (64-bit)**，安装时勾选 **Add python.exe to PATH**；或执行：

  ```powershell
  winget install Python.Python.3.12
  ```

安装完成后重开一个 PowerShell 窗口，确认版本：

```powershell
py -3.12 --version
```

应输出 `Python 3.12.x`。

### A.2 获取导出工具代码

导出工具位于 OpenInspect 源码仓库的 `python\` 目录。在工作目录（例如 `D:\work`）克隆仓库（或从源码压缩包解压出整个仓库）：

```powershell
cd D:\work
git clone https://github.com/Sunye-0816/OpenInspect.git
cd OpenInspect
```

### A.3 创建虚拟环境并安装依赖

下面的命令直接调用虚拟环境里的 `python.exe`，不需要执行 `Activate.ps1`，可以避开 Windows 默认 PowerShell 执行策略拦截：

```powershell
py -3.12 -m venv C:\temp\oi-export-venv
C:\temp\oi-export-venv\Scripts\python.exe -m pip install --upgrade pip
C:\temp\oi-export-venv\Scripts\python.exe -m pip install -e ".\python[detect]"
C:\temp\oi-export-venv\Scripts\python.exe -m pip uninstall -y av
```

> 说明：
> - 最后一行卸掉的 `av`（读写视频的库）是别的包顺带装进来的，安装包里含 GPL 的 x264、x265，转换模型用不到它。
> - Windows 上默认装的就是 CPU 版 PyTorch，模型转换不需要显卡。
> - 如果转换用的普通电脑从未装过 Microsoft Visual C++ 运行库，运行 PyTorch 时可能会报错提示 `Microsoft Visual C++ Redistributable is not installed`；下载安装 [vc_redist.x64.exe](https://aka.ms/vs/17/release/vc_redist.x64.exe) 即可（已安装 OpenInspect 的工控机自带该运行库，无需另装）。

验证工具已安装（应正常显示中文帮助信息）：

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr --help
```

### A.4 导出

**不需要自己去找或手动下载 `.pth` 权重文件**：第一次不带 `--checkpoint` 运行下面的命令时，`rfdetr` 会自动从网上下载对应尺寸的官方 COCO 权重，默认缓存在 `%USERPROFILE%\.cache\roboflow\models`（若想改缓存位置，运行前先设 `$env:RF_HOME = "D:\rf-cache"`）。

> 提示：导出过程中控制台会打印一大串 `Warning`（例如 `TracerWarning`），属于正常现象，不必理会；最后出现 `exported ...` 几行摘要就表示导出成功。

**导出分割模型**（例如 `seg-nano`、`seg-medium`）：

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr `
  --variant seg-nano `
  --out D:\oi-models\rf-detr-seg-nano-coco
```

如需再导一个 `seg-medium` 做对比：

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr `
  --variant seg-medium `
  --out D:\oi-models\rf-detr-seg-medium-coco
```

**导出检测模型**（例如 `nano`、`medium`）：

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr `
  --variant nano `
  --out D:\oi-models\rf-detr-nano-coco
```

**自己训练的检查点**：自训练权重必须通过 `--checkpoint` 指定 `.pth` 文件，并用 `--license` 填写真实的 SPDX 许可证表达式（官方权重禁止传 `--license`）：

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr `
  --variant seg-small `
  --checkpoint D:\train\best.pth `
  --license Apache-2.0 `
  --out D:\oi-models\part-seg-v1
```

导出成功后，控制台会打印输入形状、输出形状（分割模型含 `masks`）和类别槽位数，例如：

```text
exported rf-detr-seg-nano -> D:\oi-models\rf-detr-seg-nano-coco
  input: 1x3x312x312 (float32, rgb)
  outputs: dets [1, 100, 4], labels [1, 100, 91], masks [1, 100, 78, 78]
  classes: 80 non-empty / 91 slot(s)
```

目标目录中应恰好有两个文件：`model.onnx` 和 `model.json`。如果输出目录里已经存在 `model.onnx` 或 `model.json`，工具会报错拒绝覆盖（防止误覆盖正在用的模型）；支持中文路径以及输出到与系统临时目录不同的磁盘分区。

### A.5 放到工控机

在界面里导入（第 4.1 节），或者把**整个目录**复制到数据目录的 `models\`（写入需要**以管理员身份运行 PowerShell**），界面里马上能看到：

```powershell
New-Item -ItemType Directory -Force "C:\ProgramData\OpenInspect\models" | Out-Null
Copy-Item -Recurse "D:\oi-models\rf-detr-seg-nano-coco" "C:\ProgramData\OpenInspect\models\"
```

### A.6 手写流程 JSON

- `model_path` 必须指向 **`model.onnx` 文件本身**（不是目录，也不是 `model.json`）；算子会自动在同一目录读取 `model.json`。
- 流程文件保存在 `C:\ProgramData\OpenInspect\flows\` 时，所有以 `_path` 结尾的参数都会**按流程文件所在目录解析相对路径**，推荐写成相对路径（JSON 中用正斜杠 `/` 即可，不必写双反斜杠）：

  ```text
  ../models/rf-detr-seg-nano-coco/model.onnx
  ```

- 也可以写绝对路径（JSON 中用正斜杠 `/` 即可，反斜杠需写成 `\\`）：

  ```text
  C:/ProgramData/OpenInspect/models/rf-detr-seg-nano-coco/model.onnx
  ```

下面给出两个可直接用于测试的最小流程示例（用 UTF-8 编码保存到 `C:\ProgramData\OpenInspect\flows\`）：

**检测示例** `C:\ProgramData\OpenInspect\flows\bench_detect.json`：

```json
{
  "format": "openinspect.flow",
  "version": 1,
  "name": "RF-DETR 检测测速",
  "inputs": [
    {"name": "image", "type": "Image"}
  ],
  "nodes": [
    {
      "id": "det",
      "op": "detect.rf_detr",
      "params": {
        "model_path": "../models/rf-detr-nano-coco/model.onnx",
        "backend": "auto",
        "device": "auto",
        "precision": "fp32",
        "score_threshold": 0.5
      },
      "inputs": {
        "image": "input.image"
      }
    }
  ],
  "outputs": ["det.detections", "det.count"]
}
```

**分割示例** `C:\ProgramData\OpenInspect\flows\bench_segment.json`（需包含 `segment.rf_detr` 算子的安装包版本）：

```json
{
  "format": "openinspect.flow",
  "version": 1,
  "name": "RF-DETR 分割测速",
  "inputs": [
    {"name": "image", "type": "Image"}
  ],
  "nodes": [
    {
      "id": "seg",
      "op": "segment.rf_detr",
      "params": {
        "model_path": "../models/rf-detr-seg-nano-coco/model.onnx",
        "backend": "auto",
        "device": "auto",
        "precision": "fp32",
        "score_threshold": 0.5
      },
      "inputs": {
        "image": "input.image"
      }
    }
  ],
  "outputs": ["seg.detections", "seg.count"]
}
```

> 说明：`backend` 设为 `"auto"` 时按优先级自动选本机可用的推理后端（TensorRT 300、OpenVINO 200、ONNX Runtime 100；TensorRT 只有在界面里打开了“显卡加速”才可用）。若想分别测试两个后端，可把 `"backend"` 改成 `"infer.openvino"` 或 `"infer.onnxruntime"`；配 Intel 显卡的机器测试 OpenVINO GPU 时可把 `"device"` 设为 `"gpu"`（更换设备或精度前请先对比输出偏差）。

### A.7 转换后的清理

在工控机上装了虚拟环境来转换的，转完可以删掉虚拟环境和权重下载缓存，检测服务和界面照常工作：

```powershell
Remove-Item -Recurse -Force C:\temp\oi-export-venv
Remove-Item -Recurse -Force "$env:USERPROFILE\.cache\roboflow\models"
```

OpenInspect 运行时不依赖 Python、PyTorch 或原始 `.pth` 缓存，清理后检测服务与界面照常工作。

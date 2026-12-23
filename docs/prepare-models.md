# Windows 上准备 RF-DETR 模型指南

本指南说明如何在 Windows 上把 RF-DETR 检测和分割的官方权重转换为 OpenInspect 可直接加载的 `model.onnx` 与 `model.json`，并复制到工控机目录、写进流程文件、用 `oi_cli bench` 实测耗时。

> **重要（许可证限制）**：RF-DETR 官方预训练 COCO 权重（检测与分割均含 Objects365 预训练）**仅用于开发、效果测试和速度评估，严禁随产品交付给客户，也不得用于初始化随产品发布的模型**。面向客户交付的产线模型必须使用自有数据训练并确认权重许可合规，做法见 [train-models.md](train-models.md)。

## 1. 为什么需要转换，以及在哪台电脑上做

OpenInspect 检测服务（`oi_station`）和命令行工具（`oi_cli`）**不能直接读取 `.pth` 权重文件**，只能加载由导出工具生成的模型目录（包含 `model.onnx` 和 `model.json` 两个文件）。

- 转换过程需要安装 Python 和 PyTorch，但**只在转换这一步用一次**；OpenInspect 软件本身不依赖 Python 或 PyTorch。
- **推荐做法**：在另一台能正常上网的普通 Windows 电脑（或 Mac / Linux）上转换好，把输出的整个模型目录拷到工控机。
- **只有工控机时**：把 Python 虚拟环境建在临时目录（例如 `C:\temp\oi-export-venv`），转完后按本文第 7 节删掉虚拟环境和权重缓存即可，不影响检测服务运行。

## 2. 按机器性能选择模型尺寸

导出工具只允许 Apache-2.0 许可的尺寸：

- **目标检测**（算子 `detect.rf_detr`）：支持 `nano`、`small`、`medium`、`large`；检测的 `atto`、`femto`、`pico`、`xlarge`、`2xlarge` 为付费 PML 许可，导出工具会拒绝。
- **实例分割**（算子 `segment.rf_detr`）：支持 `seg-nano`、`seg-small`、`seg-medium`、`seg-large`、`seg-xlarge`、`seg-2xlarge`（6 个尺寸在 `rfdetr` 主包里均为 Apache-2.0）。

> 下面表格里的参考耗时基于 Mac M2 CPU（仅算推理，不含采图和后处理），仅作尺寸大小和速度量级参考；工控机 x86 CPU 或 Intel 显卡的实际耗时请以第 6 节的 `oi_cli bench` 实测为准。
>
> **显卡加速说明**：当前版本的显卡加速仅支持 **Intel 显卡**（通过 OpenVINO 后端，将设备参数 `device` 设为 `gpu`）；ONNX Runtime 后端仅使用 CPU。**目前还不支持 NVIDIA 显卡加速**（待后续 TensorRT 后端实现）。

### 目标检测尺寸

| `--variant` | 输入尺寸 | 参考耗时（M2 CPU） | 选用建议 |
|---|---:|---:|---|
| `nano` | `384 × 384` | 约 111 ms | 纯 CPU 工控机、节拍紧张时首选 |
| `small` | `512 × 512` | 介于 `nano` 与 `medium` 之间 | 纯 CPU 性能较好、需要更细小目标时 |
| `medium` | `576 × 576` | 约 274 ms | 高性能 CPU 或 Intel 显卡测试精度与速度平衡 |
| `large` | `704 × 704` | 更慢 | 仅建议高算力 CPU 或 Intel 显卡测试 |

### 实例分割尺寸

| `--variant` | 输入尺寸 | 掩膜格子（`R / 4`） | 查询数 `Q` | 参考耗时（M2 CPU） | 选用建议 |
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

## 3. 安装转换环境（Windows PowerShell）

以下步骤在普通用户权限的 PowerShell 中执行即可（不需要管理员权限）。

### 3.1 安装 Python 3.12（64 位）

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

### 3.2 获取导出工具代码

导出工具位于 OpenInspect 源码仓库的 `python\` 目录。在工作目录（例如 `D:\work`）克隆仓库（或从源码压缩包解压出整个仓库）：

```powershell
cd D:\work
git clone https://github.com/Sunye-0816/OpenInspect.git
cd OpenInspect
```

### 3.3 创建虚拟环境并安装依赖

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

## 4. 导出官方权重为 `model.onnx` + `model.json`

**不需要自己去找或手动下载 `.pth` 权重文件**：第一次不带 `--checkpoint` 运行下面的命令时，`rfdetr` 会自动从网上下载对应尺寸的官方 COCO 权重，默认缓存在 `%USERPROFILE%\.cache\roboflow\models`（若想改缓存位置，运行前先设 `$env:RF_HOME = "D:\rf-cache"`）。

> 提示：导出过程中控制台会打印一大串 `Warning`（例如 `TracerWarning`），属于正常现象，不必理会；最后出现 `exported ...` 几行摘要就表示导出成功。

### 4.1 导出分割模型（例如 `seg-nano`、`seg-medium`）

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

### 4.2 导出检测模型（例如 `nano`、`medium`）

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr `
  --variant nano `
  --out D:\oi-models\rf-detr-nano-coco
```

### 4.3 导出自训练检查点

用 [train-models.md](train-models.md) 里的训练工具训练时，`model.onnx` 和 `model.json` 已经一起导出，不用做这一步。只有用别的方法训练出 `.pth`，或者训练中断后想把留下的检查点导出来时才需要。

自训练权重必须通过 `--checkpoint` 指定 `.pth` 文件，并用 `--license` 填写真实的 SPDX 许可证表达式（官方权重禁止传 `--license`）：

```powershell
C:\temp\oi-export-venv\Scripts\python.exe -m oi_tools.export_rfdetr `
  --variant seg-small `
  --checkpoint D:\train\best.pth `
  --license Apache-2.0 `
  --out D:\oi-models\part-seg-v1
```

### 4.4 确认导出结果

导出成功后，控制台会打印输入形状、输出形状（分割模型含 `masks`）和类别槽位数，例如：

```text
exported rf-detr-seg-nano -> D:\oi-models\rf-detr-seg-nano-coco
  input: 1x3x312x312 (float32, rgb)
  outputs: dets [1, 100, 4], labels [1, 100, 91], masks [1, 100, 78, 78]
  classes: 80 non-empty / 91 slot(s)
```

目标目录中应恰好有两个文件：`model.onnx` 和 `model.json`。如果输出目录里已经存在 `model.onnx` 或 `model.json`，工具会报错拒绝覆盖（防止误覆盖正在用的模型）；支持中文路径以及输出到与系统临时目录不同的磁盘分区。

## 5. 复制到工控机目录并在流程里引用

按《Windows 安装与运维指南》（[install-windows.md](install-windows.md) 第 1 节），工控机的数据目录固定为 `C:\ProgramData\OpenInspect\`，写入需要**以管理员身份运行 PowerShell**。

### 5.1 复制整个模型目录

把导出得到的**整个目录**（`model.onnx` 和 `model.json` 必须放在同一个目录下）复制到 `C:\ProgramData\OpenInspect\models\`。**导出了哪个模型就拷哪个目录**（不要执行未导出目录的复制命令，否则会提示找不到路径）：

```powershell
New-Item -ItemType Directory -Force "C:\ProgramData\OpenInspect\models" | Out-Null

# 示例：拷贝导出的分割模型（按实际导出的目录名调整）
Copy-Item -Recurse "D:\oi-models\rf-detr-seg-nano-coco" "C:\ProgramData\OpenInspect\models\"

# 示例：如果也导出了检测模型，再拷贝对应目录
Copy-Item -Recurse "D:\oi-models\rf-detr-nano-coco" "C:\ProgramData\OpenInspect\models\"
```

检查文件都在位（以 `rf-detr-seg-nano-coco` 为例）：

```powershell
Get-ChildItem "C:\ProgramData\OpenInspect\models\rf-detr-seg-nano-coco"
```

应看到 `model.onnx` 和 `model.json`。

### 5.2 在流程里选用模型（网页流程编辑器 / 手写 JSON）

#### 方式一：在网页流程编辑器里配置（推荐）

日常改流程直接在浏览器界面（默认 `http://127.0.0.1:8640/`，需用工程师或管理员账号登录）里操作：

1. 点击顶栏的 **“流程”**，在左上角 **“工位”** 下拉框选中要配置的工位。
2. 点击工具栏的 **“编辑”**（如果该工位还没有流程文件，点 **“新建流程”**）。
3. 在左侧算子列表里（可在 **“搜索算子”** 框中输入 `RF-DETR` 筛选）：
   - 目标检测：在 **“检测”** 分组下找到 **“目标检测（RF-DETR）”**，拖进画布（或点一下加到画布中间）。
   - 实例分割（需使用包含 `segment.rf_detr` 的安装包版本）：在 **“分割”** 分组下找到 **“实例分割（RF-DETR-Seg）”**，拖进画布或点一下添加；其余步骤与检测相同。
4. 从输入节点的 **“图像”** 输出端口拖线连到该节点的 **“图像”** 输入端口；若希望在运行画面看到结果，点该节点输出端口上的 **“输出”** 按钮把检测结果和个数设为流程输出。
5. 点击画布上刚加入的节点，在右侧参数面板里设置参数：
   - **“模型文件”**：填入 `../models/<模型目录名>/model.onnx`（例如 `../models/rf-detr-nano-coco/model.onnx` 或 `../models/rf-detr-seg-nano-coco/model.onnx`；相对路径按流程文件所在的目录算），按回车或点一下输入框外生效。
   - **“最低置信度”**：默认 `0.5`，可按测试效果调整。
   - **“推理后端”**、**“设备”**、**“精度”**、**“最多个数”** 收在面板底部的 **“更多参数”** 里，默认折叠，一般不用改。
6. 试跑并保存：
   - 如果工位正在运行，先点顶栏的 **“停止运行”**（运行中不允许试跑和保存，避免与产线抢 CPU 和显卡）。
   - 点编辑工具栏的 **“试跑面板”**，点 **“上传样图…”**（或直接把图片拖到面板上），选中上传的样图后点 **“试跑”**（也可勾选 **“改了就试跑”**）。
   - 在试跑面板里看到检测结果与节点耗时符合预期后，点工具栏的 **“保存”**（或按 `Ctrl+S`），再点 **“完成”** 退出编辑并释放锁。

#### 方式二：手工编写流程 JSON（供 `oi_cli` 命令行测速）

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

> 说明：`backend` 设为 `"auto"` 时按优先级自动选本机可用的推理后端（OpenVINO 200 高于 ONNX Runtime 100）。若想分别测试两个后端，可把 `"backend"` 改成 `"infer.openvino"` 或 `"infer.onnxruntime"`；配 Intel 显卡的机器测试 OpenVINO GPU 时可把 `"device"` 设为 `"gpu"`（更换设备或精度前请先对比输出偏差；目前不支持 NVIDIA 显卡加速）。

## 6. 用 `oi_cli` 验证与测耗时

在工控机打开 PowerShell（如程序目录不是默认位置，把下面的 `C:\Program Files\OpenInspect` 换成实际安装目录）。如需控制台正常显示中文输出，先执行 `chcp 65001`。

### 6.1 查看已装插件与推理后端

```powershell
chcp 65001
& "C:\Program Files\OpenInspect\bin\oi_cli.exe" "C:\Program Files\OpenInspect\bin\plugins"
```

确认输出里能看到 `detect.rf_detr`（或 `segment.rf_detr`），以及可用的推理后端（`infer.openvino`、`infer.onnxruntime`）。

### 6.2 单张图试跑检查结果

```powershell
& "C:\Program Files\OpenInspect\bin\oi_cli.exe" run `
  "C:\ProgramData\OpenInspect\flows\bench_detect.json" `
  "D:\test_images\sample.png" `
  --plugins "C:\Program Files\OpenInspect\bin\plugins"
```

确认能正常加载模型并输出检测结果与耗时，无报错。

### 6.3 用 `oi_cli bench` 测稳定耗时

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

## 7. 在工控机上转换后的清理

如果是在工控机本地装了虚拟环境来转换，转完并复制到 `C:\ProgramData\OpenInspect\models\` 之后，可以直接删掉临时虚拟环境和权重下载缓存，释放磁盘空间：

```powershell
Remove-Item -Recurse -Force C:\temp\oi-export-venv
Remove-Item -Recurse -Force "$env:USERPROFILE\.cache\roboflow\models"
```

OpenInspect 运行时不依赖 Python、PyTorch 或原始 `.pth` 缓存，清理后检测服务与界面照常工作。

---

**再次提醒**：通过上述默认命令导出的官方 COCO 权重在 `model.json` 的 `source` 字段中带有 `development and testing only, do not ship` 标记，**只能用于本机测试和选型评估，切勿随产品交给客户**。

# Windows 安装与运维指南

本指南适用于 64 位 Windows 10 / 11 工控机（推荐使用 Windows 10 1903 / 内部版本 18362 及以上；更早版本不支持中文安装路径）。

## 1. 安装与目录结构

双击 `OpenInspect-<版本>-win64-setup.exe`，按向导完成安装（需要管理员权限）。

> **SmartScreen 提示**：当前安装包尚未购买代码签名证书，Windows Defender SmartScreen 可能会弹出“Windows 已保护你的电脑 / 未知发布者”。确认安装包来源可信后，点击 **更多信息 → 仍要运行** 即可。

安装过程会自动检查并按需静默安装配套的 Microsoft Visual C++ 运行库（如系统缺少或版本较旧），随后注册并启动 Windows 服务 `OpenInspect`（自动启动、LocalSystem 账号、异常退出后自动重启），并添加专用网络与域网络的防火墙入站规则。

装好后分为两个目录：

- **程序目录**（默认 `C:\Program Files\OpenInspect\`，安装时可改）：
  - `bin\`：`oi_station.exe`、`oi_cli.exe`、`oi_core.dll`、`add-user.ps1` 及运行所需的 DLL。
  - `bin\plugins\`：算子、相机驱动插件，以及 `onnxruntime\`、`openvino\` 推理运行库。勾了“NVIDIA 显卡推理”组件时还有 `oi_plugin_infer_tensorrt.dll`（见第 9 节）。
  - `bin\plugins\ocr_models\`：文字识别的模型（PP-OCRv6，约 176 MB），“文字识别（OCR）”组件，默认就装。
  - `ui\`：网页界面静态文件。
  - `training\`：模型训练工具，勾了“模型训练”组件才有（见第 8 节）。
  - `licenses\`：OpenInspect 与所有随包分发第三方组件的许可证全文及汇总 `THIRD-PARTY-NOTICES.txt`。
  - `examples\`：示例工位与流程模板。
- **数据目录**（固定为 `C:\ProgramData\OpenInspect\`，仅 SYSTEM 与管理员可写、普通用户只读）：
  - `station.json`：工位配置（首次安装自动放入模拟相机示例）。
  - `flows\`、`models\`：流程文件与深度学习模型目录。
  - `users.json`：登录账号文件（只存 Argon2id 密码哈希）。
  - `data\`：审计日志 `audit.jsonl`、配置备份与存图。
  - `logs\`：Windows 服务运行日志 `oi_station.log`。

装完后在开始菜单点击 **OpenInspect → OpenInspect** 即可用 Microsoft Edge 打开界面（默认 `http://127.0.0.1:8640/`）。

## 2. 管登录账号

首次安装且尚无账号时，完成页默认勾选“现在建第一个管理员账号”，点“完成”后会弹出命令行窗口引导创建。第一个管理员只能这样在工控机上建，网页上建不了。

之后都在界面的“账号”页里做，改完马上生效，不用重启服务：

- **管理员**：加账号，改别人的角色（操作工、工程师、管理员），重设别人的密码，删账号。自己的账号不能删、角色不能改，所以总会剩一个管理员。
- **每个人**：改自己的密码，要先输现在的密码。
- 账号被改了角色、重设了密码或者删掉的人，正在用的页面会马上提示重新登录；PLC 用这个账号连 OPC UA 的也会断开。

管理员忘了密码，或者批量装机时，用下面两种方式（角色可选 `admin` 管理员、`engineer` 工程师、`viewer` 操作工，密码至少 8 位）。服务开着也能用：

- **开始菜单**：点击 **OpenInspect → 添加账号**（自动请求管理员权限，按提示输入账号名、角色和两遍密码）。
- **命令行**（以管理员身份运行）：

  ```powershell
  & "C:\Program Files\OpenInspect\bin\oi_station.exe" `
    --users "C:\ProgramData\OpenInspect\users.json" `
    --data-dir "C:\ProgramData\OpenInspect\data" `
    --add-user zhang --role engineer
  ```

  重设密码把最后一行换成 `--set-password <名>`，改角色是 `--set-role <名> --role admin`，删账号是 `--remove-user <名>`，看有哪些账号是 `--list-users`。

  务必加上 `--data-dir`，确保账号变更记入与服务相同的 `audit.jsonl`。

  批量装机需要免交互输入密码时，可通过管道传入：

  ```powershell
  '<密码>' | & "C:\Program Files\OpenInspect\bin\oi_station.exe" --users "C:\ProgramData\OpenInspect\users.json" --data-dir "C:\ProgramData\OpenInspect\data" --add-user <名> --role admin
  ```

  注意：
  - 密码会留在脚本和 PowerShell 历史里，请妥善保管或及时清理；
  - Windows PowerShell 5.1 经管道传给程序时按 ASCII 编码，密码里不要有中文。

## 3. 修改端口与开启局域网访问

默认仅监听 `127.0.0.1:8640`（仅本机浏览器可访问；GigE 相机的图像流不受此选项影响，专用/域网络防火墙规则总是会添加）。

需要修改端口（范围 `1024~65535`）或允许局域网内其它电脑访问界面时，**再运行一次当前版本的安装程序**：

1. 向导会自动回填上次选过的组件、端口和局域网开关。
2. 在“网络设置”页修改端口或勾选“允许局域网里别的电脑用浏览器打开界面”。
3. 勾选局域网访问时，系统要求至少已存在一个账号；若尚无账号，向导会询问是否立即创建第一个管理员账号。启用后服务会自动带上 `--listen 0.0.0.0 --allow-host <计算机名>`，其它电脑可通过 IP 或计算机名访问。

注意：防火墙规则只对“专用网络”和“域网络”生效。网口被识别成“公用网络”时别的电脑打不开界面；没有网关的网口常显示“未识别的网络”，默认也算公用。遇到这种情况，请先在 Windows 网络设置里把该网络改成专用网络。

## 4. 示例工位与切换真实相机

首次安装放入的 `station.json` 使用 Aravis 模拟相机 `Fake_1`（640×480、每秒 2 帧）与亮点计数示例流程，不接实体相机也能立即在运行画面看到检测结果与判定。

支持 GigE Vision（网口）和 USB3 Vision 接口的工业相机。USB3 相机第一次用要先换驱动，见第 10 节。换成真实相机：

1. 用工程师或管理员账号登录界面，停止运行，打开“流程”页，点上面的“相机：Fake_1”。
2. 列表里是找到的网口和 USB3 相机，选一台，点“保存”。从模拟相机换过来时，“去掉写给原来那台相机的参数”保持勾上。打不开的相机选不了，
   下面写着原因，处理好以后点“重新查找”。查不到的网口相机可以选“自己写”，填它的 IP。
3. 点“编辑”改检测流程，保存后开始运行。

加工位、写曝光这些相机参数，还要改 `C:\ProgramData\OpenInspect\station.json`（格式见 [ARCHITECTURE.md](ARCHITECTURE.md) 的“工位文件”），
改好以后重启服务：

```powershell
Restart-Service OpenInspect
```

要和 PLC 或 MES 对接时，用管理员账号登录界面，在“对接”页里配，保存马上生效，见 [OPC UA 对接说明](io-opcua.md) 和 [MES 对接说明](io-mes-http.md)。

要让 PLC 触发拍照时，先在“流程”页给工位选拍照方式，再在“对接”页填 PLC 的地址，见 [PLC 触发拍照](io-plc-trigger.md)。

## 5. 升级与卸载

- **升级**：直接运行新版本的安装程序即可。安装程序会先停止旧服务、等待 `bin\` 下文件释放、只替换程序目录下的程序与界面文件，再更新并启动服务。**数据目录中的工位文件、流程、模型、账号和记录都不会被覆盖或删除。**（若要更换安装目录，需先卸载旧版本。）
- **卸载**：从开始菜单点击 **OpenInspect → 卸载 OpenInspect** 或在系统“应用和功能”中卸载。卸载会停止并删除服务、移除防火墙规则、开始菜单快捷方式、注册表项与程序目录。交互卸载时会询问是否同时删除数据目录（默认“否”）；静默卸载一律保留数据目录。

## 6. 静默安装与静默卸载

适合批量装机与自动化脚本（需以管理员身份运行）。安装程序和卸载程序都是窗口程序，PowerShell 直接运行不会等它结束，也拿不到退出码；脚本里请用 `Start-Process -Wait -PassThru`：

```powershell
# 静默安装并等待完成、检查退出码（/D= 必须放在最后且不加引号）
$p = Start-Process -FilePath .\OpenInspect-0.1.0-win64-setup.exe -ArgumentList '/S /PORT=9000' -Wait -PassThru
$p.ExitCode   # 0 是装好了；2 是没装成（参数不对、不满足安装条件或某一步失败）

# 自定义目录与局域网开关示例（/D= 放在最后且不加引号）
$p = Start-Process -FilePath .\OpenInspect-0.1.0-win64-setup.exe -ArgumentList '/S /PORT=9000 /LAN=1 /D=D:\OpenInspect' -Wait -PassThru

# 训练电脑：同时装“模型训练”组件（默认不装）
$p = Start-Process -FilePath .\OpenInspect-0.1.0-win64-setup.exe -ArgumentList '/S /TRAINING=1' -Wait -PassThru

# 有 NVIDIA 显卡的工控机：同时装“NVIDIA 显卡推理”组件（默认不装）
$p = Start-Process -FilePath .\OpenInspect-0.1.0-win64-setup.exe -ArgumentList '/S /GPU=1' -Wait -PassThru

# 不读文字的工控机：不装“文字识别（OCR）”的模型，少占约 176 MB（默认装）
$p = Start-Process -FilePath .\OpenInspect-0.1.0-win64-setup.exe -ArgumentList '/S /OCR=0' -Wait -PassThru

# 静默卸载（不删除数据目录）
& "C:\Program Files\OpenInspect\uninstall.exe" /S
```

- 卸载程序会先把自己复制到临时目录再运行，原来的进程马上就会退出；脚本里若要紧接着重装，请先轮询等到 Windows 服务 `OpenInspect` 不存在后再继续。
- 再次静默运行安装程序时，未在命令行指定的 `/LAN=`、`/PORT=`、`/TRAINING=`、`/GPU=`、`/OCR=` 会沿用上次安装记住的值。从还没有文字识别的旧版本升级时，会装上它的模型。
- 第一次静默安装就需要开启局域网访问时，请按以下三步操作：
  1. 先静默安装（此时尚无账号，即使带了 `/LAN=1` 也会自动退回只允许本机访问）。
  2. 用装好的程序建第一个管理员账号：

     ```powershell
     & "<安装目录>\bin\oi_station.exe" --users "C:\ProgramData\OpenInspect\users.json" --data-dir "C:\ProgramData\OpenInspect\data" --add-user <名> --role admin
     ```

  3. 再执行一次静默安装开启局域网访问：`/S /LAN=1`。

## 7. 排障与日志位置

- **服务运行日志**：`C:\ProgramData\OpenInspect\logs\oi_station.log`（每行带精确到毫秒的本地时间；单个文件超过 10 MiB 自动轮转为 `oi_station.1.log` …，最多保留 10 个文件）。
- **审计日志**：`C:\ProgramData\OpenInspect\data\audit.jsonl`（记录服务启停、登录、账号与配置修改）。
- **VC++ 运行库安装失败**：查看 `%TEMP%\dd_vcredist_*.log`。

## 8. 训练电脑

训练模型、把 `.pth` 权重转换成软件用的模型，在一台能上网、最好有 NVIDIA 显卡的电脑上做，产线工控机不用装：

1. 用同一个安装程序，在选组件那一页勾上“模型训练”（默认不勾）。已经装过的再运行一次安装程序勾上就行。
2. 用管理员账号登录界面，打开“模型”页，点“安装训练环境”。软件先查显卡、磁盘和网络，再下载安装 PyTorch 等（几 GB），最后自己训练
   一次很小的，确认能用。不用另外装 Python，也不用敲命令。
3. 训练好的模型在“模型”页下载，拿到工控机的“模型”页导入。

- 显卡：要 NVIDIA 的 GTX 16 系列、RTX 20 系列或更新的型号，驱动 580 以上。没有合适的显卡也能训练，只是慢很多。
- 训练环境默认装在 `C:\ProgramData\OpenInspect\data\training`，也可以换到别的盘的根目录下（例如 `D:\OpenInspect-training`）。
- 以后不训练了：先在“模型”页的“训练环境”里点“删除训练环境”，再运行一次安装程序去掉“模型训练”。装在别的盘时，卸载软件不会删那个目录，
  不要了自己删。

## 9. 有 NVIDIA 显卡的工控机

工控机上有 GTX 16、RTX 20 系列或更新的 NVIDIA 显卡时，检测、分割和缺陷检测的模型可以在显卡上跑：

1. 装好显卡驱动，在选组件那一页勾上“NVIDIA 显卡推理”（默认不勾）。已经装过的再运行一次安装程序勾上就行。
2. 用管理员账号登录界面，在“模型”页的“显卡加速”里装 NVIDIA 的运行库。它不在安装包里，要另外下载，可以在别的电脑上下好拷过来。
3. 显卡检查通过以后，点“打开显卡加速”。

每一步怎么做、检查没通过怎么办，见 [用 NVIDIA 显卡加速](gpu-acceleration.md)。

## 10. USB3 相机第一次用：换成 WinUSB 驱动

USB3 工业相机要用 Windows 自带的 WinUSB 驱动，OpenInspect 才能打开它。厂商软件（海康 MVS、巴斯勒 pylon 等）装的是厂商自己的驱动，
用那个驱动时别的软件都打不开相机。每台相机在每台电脑上换一次，不用另外下载：

1. 买相机时认准 **USB3 Vision** 接口标准，普通的 USB 摄像头和厂商私有协议的相机用不了。相机插在 USB 3.0 的口上（一般是蓝色的），
   插机箱背面主板上的口，不要经过前面板的延长线或没有供电的集线器。
2. 退出厂商的相机软件，用管理员账号打开“设备管理器”，点菜单 **查看 → 依连接排序设备**。
3. 找到相机。装过厂商软件的，名字一般是相机的型号；没装过的是“USB Composite Device”，下面挂着名字带“USB3 Vision”或相机型号的两三个
   设备，要选的是上面这个“USB Composite Device”，不是下面挂着的。拿不准时拔掉相机，看哪一个消失。
4. 右键点它 → **更新驱动程序 → 浏览我的电脑以查找驱动程序 → 让我从计算机上的可用驱动程序列表中选取**。
5. 去掉“显示兼容硬件”的勾（没有这个勾就直接选类别），类别选 **通用串行总线设备**，厂商和型号都选 **WinUsb Device**，点“下一步”。
   提示“不推荐安装这个驱动”时点“是”。
6. 装完后，相机在设备管理器里显示在“通用串行总线设备”下面。回到界面的“流程”页，点“相机”，再点“重新查找”，这台相机能选就行了。

- 换了驱动以后，厂商软件看不到这台相机。要用厂商软件改相机设置时换回来：在设备管理器里右键点相机 → **卸载设备**，勾上“删除此设备的
  驱动程序软件”（有这个勾时），拔掉相机再插上；还不行就重装一遍厂商软件的驱动。
- 界面上写“被别的程序占着”：别的软件正开着这台相机，关掉它。WinUSB 同时只让一个程序打开相机。
- 完全查不到相机：先看设备管理器里有没有它。没有时换 USB 口、换线、看相机的供电；主板的 USB 3.0 驱动太旧也会这样。
- 这一节按微软和相机软件厂商的说明写成，还没有在真的 USB3 相机上走过一遍，现场和说明对不上时告诉我们。

---
name: asset-engineering
description: 检查授权自有工程中的游戏资产和数据文件，包括 glTF 或 GLB 资源完整性、DDS 纹理、图像解码、音视频流信息、着色器编译、SPIR-V 验证、Android 和 Apple 平台资源，以及 SQLite、XML、JSON、CSV 数据质量。用于导入失败排查和发布前质量检查。
---

# 游戏资产检查

只处理用户选定的普通工程资产及其授权范围内的依赖。保持 Codex 工作目录为项目根，使用当前沙箱与审批。不执行目标程序、项目脚本或宏，不读取凭据或私有配置，不跟随链接或访问远程资源。授权不足或缺依赖时，报告限制并停止对应检查。

使用受控的 Python 3.11+ 绝对路径和本技能安装目录内的 [asset.py](scripts/asset.py)。以下 PowerShell 示例中，$python 和 $check 分别是解释器与脚本的绝对路径。先看探测结果，再选择相关命令。

每次执行前，将 `$check` 设为当前已核验技能目录中的脚本绝对路径，在同一条 PowerShell 命令中读取宿主清单并检查解释器。禁止通过环境变量选择工具。路径是数据，勿回显本机目录。

~~~powershell
$manifest = [IO.Path]::Combine([IO.FileInfo]::new($check).Directory.Parent.Parent.FullName, 'manifest.json')
$entry = (Get-Content -LiteralPath $manifest -Raw -Encoding UTF8 | ConvertFrom-Json).toolchain.files.python
$python = [string]$entry.path
if ($python -notmatch '^[A-Za-z]:[\\/]' -or (Get-FileHash -LiteralPath $python -Algorithm SHA256 -ErrorAction Stop).Hash -ne $entry.sha256) { throw 'Run Setup.ps1' }
& $python -I -B -S $check probe
& $python -I -B -S $check "Models/Scene 01.glb"
& $python -I -B -S $check "Textures/button.png"
& $python -I -B -S $check "Textures/bark.dds"
& $python -I -B -S $check "Audio/click.wav"
& $python -I -B -S $check "Video/intro.mp4"
& $python -I -B -S $check "Shaders/ui.hlsl" --stage ps --entry main
& $python -I -B -S $check "Shaders/ui.vert"
& $python -I -B -S $check "Shaders/ui.spv"
& $python -I -B -S $check "Data/levels.json"
& $python -I -B -S $check "Data/dialogue.xml"
& $python -I -B -S $check "Data/items.csv"
~~~

- glTF 2.0 和 GLB 使用 Khronos Validator。校验场景、内嵌数据和场景目录内引用的 .bin、PNG、JPEG、WebP、KTX2 文件。相对 URI 以场景文件所在目录为准，拒绝上级路径、绝对路径、网络地址、链接及未支持的格式。场景和依赖合计最多 64 MiB，外部资源最多 128 个。用 externalResourceCount 和 externalResourcesLoaded 核实实际读取情况。没有外部引用时数量为 0。检查不保证目标引擎能解码所有纹理扩展。
- DDS 用 DirectXTex 的 texdiag info 核对格式、尺寸、层数和 mip 级数。texconv 只列出安装位置，不执行纹理转换。
- 图像使用 Windows 图像解码器。WAV 检查 PCM 参数与帧完整性。其余媒体由 FFprobe 从管道提取音视频流，不播放。流信息不能证明整段可解码。
- HLSL 只使用 EngineeringTools/dxc/bin 内与本机架构匹配的 dxc.exe、dxcompiler.dll 和 dxil.dll。按实际入口选择 vs、ps 或 cs。GLSL 按 .vert、.frag 或 .comp 使用 glslc 并用 spirv-val 校验临时结果。独立 .spv 直接校验。不加载外部 include 文件。
- JSON 拒绝重复键与非标准数字。XML 禁止 DTD。CSV 或 TSV 检查引号和每行列数。只接受项目相对文件，单文件上限 64 MiB。编译产物只存在于隔离临时目录。

asset.py 退出码 0 表示所选检查通过，1 表示格式或编译失败，2 表示缺工具、范围不符或检查无法完成。

## 平台资源

用本技能内 [platforms.py](scripts/platforms.py) 的绝对路径作为 $platform。先用 probe 核对 supported 和 unavailable，再按需选择对应检查。使用本地项目中的普通文件或目录，输入资料合计最多 32 MiB。

~~~powershell
& $python -I -B -S $platform probe
& $python -I -B -S $platform apktool
& $python -I -B -S $platform android "Packages/Sample.apk"
& $python -I -B -S $platform interface "Packages/Sample.app"
& $python -I -B -S $platform sqlite "Data/levels.sqlite"
~~~

- apktool 只通过 REA 核对配套客户端版本。android 使用 REA 的 inspect_android_package 和配套 JADX 0.8.0，对自有 APK 静态汇总类、资源、声明权限和组件数量。不运行应用，不校验签名。请勿用版本探测表示已检查 APK。
- interface 读取 .app 目录的 Info.plist 和 .nib 资源，汇总界面文档、对象与连接。单独的 plist 和 assets 分别依赖 macOS 的 plutil 和 assetutil，Windows 上不可用。
- sqlite 只核对表、索引、视图和触发器数量。使用不含用户资料、已关闭且不带 WAL、SHM 或日志文件的独立工程样本，不读取数据行。

报告具体文件、检查工具、可核实指标与诊断，说明未验证范围。缺少配套工具时，明确说明所需的 EngineeringTools 或原生 REA 组件，禁止自动下载。

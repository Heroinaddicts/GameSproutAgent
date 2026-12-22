---
name: asset-engineering
description: 检查授权自有工程中的游戏资产和数据文件，包括 glTF 或 GLB 规范验证、DDS 纹理、图像解码、音视频流信息、着色器编译、SPIR-V 验证以及 XML、JSON、CSV 数据质量。用于导入失败排查和发布前质量检查。
---

# 游戏资产检查

只处理用户选定的普通工程资产。保持 Codex 工作目录为项目根，使用当前沙箱与审批。不执行目标程序、项目脚本或宏，不读取凭据或私有配置，不跟随链接，不加载场景外部资源。授权不足或缺依赖时，报告限制并停止对应检查。

使用受控的 Python 3.11+ 绝对路径和本技能安装目录内的 [asset.py](scripts/asset.py)。以下 PowerShell 示例中，$python 和 $check 分别是解释器与脚本的绝对路径。先看探测结果，再选择相关命令。

~~~powershell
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

- glTF 2.0 和 GLB 使用 Khronos Validator。只校验给定字节及内嵌资源。附属文件仍需用户授权后逐个检查。
- DDS 用 DirectXTex 的 texdiag info 核对格式、尺寸、层数和 mip 级数。texconv 只列出安装位置，不执行纹理转换。
- 图像使用 Windows 图像解码器。WAV 检查 PCM 参数与帧完整性。其余媒体由 FFprobe 从管道提取音视频流，不播放。流信息不能证明整段可解码。
- HLSL 使用 Windows SDK 的 DXC。按实际入口选择 vs、ps 或 cs。GLSL 按 .vert、.frag 或 .comp 使用 glslc 并用 spirv-val 校验临时结果。独立 .spv 直接校验。不加载外部 include 文件。
- JSON 拒绝重复键与非标准数字。XML 禁止 DTD。CSV 或 TSV 检查引号和每行列数。只接受项目相对文件，单文件上限 64 MiB。编译产物只存在于隔离临时目录。

报告具体文件、检查工具、可核实指标与诊断，说明未验证范围。退出码 0 表示所选检查通过，1 表示格式或编译失败，2 表示缺工具、范围不符或检查无法完成。缺少 Khronos Validator 或 FFprobe 时，明确说明需要配套的 EngineeringTools，禁止自动下载。

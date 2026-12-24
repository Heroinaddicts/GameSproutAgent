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

## 可选的 Codex 工程检查

仅当用户明确为一个项目中的专用验证会话选择了文件时，才使用 [check_hook.py](scripts/check_hook.py)。普通对话直接使用上面的单次检查。不要替用户写入配置或信任任何 Hook。需要根会话的原生线程 ID，不能用标题、任务名或子 Agent 的 ID 代替。指定会话的每轮结束都会检查，建议单独开一个会话，完成后由用户撤销配置。

在项目根执行。复用本页开头核实的解释器、安装目录及当前沙箱。以下示例由用户提供 `$sessionId`，`$role` 是用户为表格检查专门配置的原生 Agent 角色。省略两个 `--agent-*` 参数即可关闭子检查。不要选择通用阅读角色。

~~~powershell
$hook = [IO.Path]::Combine([IO.FileInfo]::new($check).Directory.FullName, 'check_hook.py')
$root = (Get-Location).Path
& $python -I -B -S $hook config --project $root --session-id $sessionId --asset "Data/levels.json" --agent-type $role --agent-asset "Data/items.csv"
~~~

只打印当前机器的原生 `.codex/hooks.json` 内容，含本地绝对路径，不要把它贴到对话或提交到仓库。用户须在本机核对项目、会话、角色、文件及命令路径，再自行合入已信任项目的配置。保留其他声明，不重复配置同一检查。通过原生 Hook 清单逐项核对命令及摘要，用户显式信任后，在该会话重新核对加载状态。项目或命令未获信任、检查未加载、超时或工具失效时，一律报告未核验。移动项目或更新工具后需重新生成并确认。撤销时移除对应声明，核对重新加载后的清单。

- 根 `Stop` 检查根目标。`SubagentStop` 仅检查同一会话树内匹配指定角色的独立目标。只检查授权的普通项目相对文件，单文件最多 64 MiB。JSON、XML、CSV、TSV、WAV 复用 asset.py 的相同检查，格式通过只说明对应检查通过。
- 首次发现格式不合规或产物不符时，Codex 可在本轮退回修正。已经退回仍不符或无法核验时，结束本次检查并报告阻碍。检查器不启动重试。若命令自身超时或启动失败，原生 Stop 记录失败，避免持续触发推理。
- `PreToolUse` 仅在模型调用 `update_goal` 标记 `complete` 前复核。失败或缺件时拒绝该次完成，保留原生暂停和受阻处理。命令无法启动时 Codex 的失败策略会保护匹配的工具调用，需先修复或撤销配置。它不接管用户通过客户端直接修改目标的动作。Hook 运行结束不代表整个目标已通过验收。

核对已有静态库时，由用户提供可信构建中独立记录的 SHA256（小写十六进制），不能从待检文件、项目脚本或项目内自报的结果取期望值。每个工程使用自己的目录、原生会话和已确认摘要。可将同样的 `--asset` 与 `--sha256` 用于上面的 config，子目标对应 `--agent-asset` 和 `--agent-sha256`。

~~~powershell
& $python -I -B -S $hook check --project $root --asset "Release/library.lib" --sha256 $verifiedHash
~~~

仅比较一个已有的非空 .lib 或 .a 文件，退出码 0 表示与核实过的原件一致，1 表示不一致，2 表示无法核对。此操作不加载库，不执行构建，也不能证明当前源码已重新编译、测试或满足业务要求。

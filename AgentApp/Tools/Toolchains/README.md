# 工程技能和 Windows 工具包

会话通过 Codex 的 `skills/extraRoots/set` 读取程序旁的 `AgentSkills`，用 `skills/list` 查询可用技能。每个技能包含说明和脚本。模型在原生回合里按需要调用命令，沿用当前项目、工作目录、审批与沙箱。REA 的[文件分析和指南](../REA/README.md)另有入口，不把这些脚本计入 REA 官方工具数。

| 技能 | 能验证什么 | 需要注意 |
| --- | --- | --- |
| [.NET](../Skills/dotnet-engineering/SKILL.md) | 目标框架、离线依赖、MSBuild、Roslyn 诊断、公共 API 兼容性和 VSTest | 构建和测试会执行工程代码。只对可信且获准的工程执行。先解决缺失引用，再判断源码错误。 |
| [C++](../Skills/cpp-engineering/SKILL.md) | VS、Ninja、CMake、CTest、Clang 语法与格式检查 | 工程仍需对应平台的 SDK 和编译环境。空测试集不能证明通过。 |
| [资产](../Skills/asset-engineering/SKILL.md) | glTF、GLB、DDS、图像、媒体、着色器和常见数据格式 | glTF 只核对给定内容及内嵌资源。texconv 仅探测，媒体只读元数据。 |
| [Web 和移动端](../Skills/web-engineering/SKILL.md) | JS、TS、Wasm、WAT、Python、Java 及 Android 单文件资源 | 单文件检查不保证整个项目能构建，不运行网页、APK 或 Wasm 模块。 |

## 在会话里使用

选中技能并说明要检查的文件、目标框架和允许的操作。可先要求「只执行 probe 并列出缺少的工具」。技能的 `probe` 列出本机工具和随包依赖。只有实际检查结果才能判断样例是否通过。普通消息无需选择技能。技能放在待发消息里时，在新回合加载。

工程脚本使用明确位置的 Python 3.11 或更高版本。主机仍需按任务准备对应的 .NET SDK、Visual Studio、Windows SDK、CMake、Java、Android SDK、Node、TypeScript、图像及着色器工具。脚本不代替系统安装程序。未找到依赖时检查相应技能的 `probe` 输出和原始诊断。

## 准备可复验的构建

1. [技能部署程序](../Skills/deploy.py)随适配模块构建运行。它核对说明、脚本和清单，摘要写入构建目录下的 `AgentSkillsManifest.h`。无需写入用户主目录。
2. 在受控机器上使用[工程包部署程序](deploy.py)准备离线缓存。仅显式执行 `--fetch` 会取回缺失的包。缓存也可以由已核实的本机文件提供。下面是 Windows ARM64 完整工具包示例，含可选的 LLVM 23.1.7，解包需带 `compression.zstd` 的 Python 3.14 或更高版本。

   ```powershell
   $python = 'C:\Program Files\Python315\python.exe'
   $packages = 'D:\LocalAgent\build-tools\agent-engineering\arm64'
   & $python -I -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --fetch --with-llvm
   ```

3. 按[配套运行包流程](../Codex/README.md)配置并构建。Visual Studio 与命令行共用 CMake 目标。默认缓存位于主仓 `build-tools/agent-engineering/<arch>`。也可在配置时用 `-DAGENTAPP_ENGINEERING_PACKAGES:STRING=<绝对缓存目录>` 明确指定缓存。新增缓存后重新配置 CMake。无缓存时基础客户端仍可构建，依赖随包工具的检查会报告缺项。
4. CMake 通过 `AgentAppEngineeringTools` 把锁定内容部署到程序旁的 `EngineeringTools`。现有目录与预期文件不符时构建报错。变更工具包时使用新的构建目录，避免覆盖正在使用的文件。验收时检查 CTest 清单确实包含 `Agent.Tools.EngineeringSkills`、`Agent.Tools.DotNetCpp`、`Agent.Tools.AssetWeb` 和 `Agent.Execution.NativeEngineering`。

完整 ARM64 缓存包括 FFmpeg 和 FFprobe、WABT 1.0.42、Khronos glTF Validator、DirectXTex、NETStandard.Library 2.0.3、Microsoft.NETCore.Platforms 1.1.0、LLVM 编译器及资源头文件。WABT 使用上游 Windows x64 构建。具体来源和固定摘要见 [deploy.py](deploy.py)。安装包中的两个 NuGet 包只覆盖基础引用，其他项目依赖需从获准的本地源提供。

以下命令只核对安装结果。将 `$app` 指向实际构建目录中的可执行文件。x64 构建使用 `--arch x64` 并省略 ARM64 LLVM 选项。

```powershell
& $python -I -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --app $app --verify --with-llvm
```

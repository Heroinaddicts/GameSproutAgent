# 工程技能和 Windows 工具包

会话通过 Codex 的 `skills/extraRoots/set` 读取程序旁的 `AgentSkills`，用 `skills/list` 查询可用技能。每个技能包含说明和脚本。模型在原生回合里按需要调用命令，沿用当前项目、工作目录、审批与沙箱。REA 的[文件分析和指南](../REA/README.md)另有入口，不把这些脚本计入 REA 官方工具数。

| 技能 | 能验证什么 | 需要注意 |
| --- | --- | --- |
| [.NET](../Skills/dotnet-engineering/SKILL.md) | 目标框架、离线依赖、MSBuild、Roslyn 诊断、公共 API 兼容性、VSTest 和 REA 托管资料准备 | 构建和测试会执行工程代码。只对可信且获准的工程执行。准备方法导入资料使用微软 ILDasm 与 REA，接口核对需已有的完整原生观察记录。 |
| [C++](../Skills/cpp-engineering/SKILL.md) | VS、Ninja、CMake、CTest、Clang 语法与格式检查 | 工程仍需对应平台的 SDK 和编译环境。空测试集不能证明通过。 |
| [资产](../Skills/asset-engineering/SKILL.md) | glTF、GLB、DDS、图像、媒体、着色器和常见数据格式 | glTF 只核对给定内容及内嵌资源。texconv 仅探测，媒体只读元数据。 |
| [Web 和移动端](../Skills/web-engineering/SKILL.md) | JS、TS、Wasm、WAT、Python、Java 及 Android 单文件资源 | 单文件检查不保证整个项目能构建，不运行网页、APK 或 Wasm 模块。 |

## 在会话里使用

选中技能并说明要检查的文件、目标框架和允许的操作。可先要求「只执行 probe 并列出缺少的工具」。技能的 `probe` 列出本机工具和随包依赖。只有实际检查结果才能判断样例是否通过。普通消息无需选择技能。技能放在待发消息里时，在新回合加载。

工程脚本使用明确位置的 Python 3.11 或更高版本。主机仍需按任务准备对应的 .NET SDK、Visual Studio、Windows SDK、CMake、Java、Android SDK、Node、TypeScript、图像及着色器工具。脚本不代替系统安装程序。未找到依赖时检查相应技能的 `probe` 输出和原始诊断。

## 准备可复验的构建

1. [技能部署程序](../Skills/deploy.py)随适配模块构建运行。它核对说明、脚本和清单，摘要写入构建目录下的 `AgentSkillsManifest.h`。其中 .NET 技能包含 `dotnet.py`、`rebuild.py`、`native.py`、`backend.py`。增加脚本后，构建程序先按已安装清单和原构建摘要核对现有文件，再整体替换技能目录。无需写入用户主目录。
2. 在受控机器上使用[工程包部署程序](deploy.py)准备离线缓存。仅显式执行 `--fetch` 会取回缺失的包。缓存也可以由已核实的本机文件提供。下面是 Windows ARM64 完整工具包示例，含可选的 LLVM 23.1.7，解包需带 `compression.zstd` 的 Python 3.14 或更高版本。

   ```powershell
   $python = 'C:\Program Files\Python315\python.exe'
   $packages = 'D:\LocalAgent\build-tools\agent-engineering\arm64'
   & $python -I -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --fetch --with-llvm
   ```

3. 按[配套运行包流程](../Codex/README.md)配置并构建。Visual Studio 与命令行共用 CMake 目标。默认缓存位于主仓 `build-tools/agent-engineering/<arch>`。也可在配置时用 `-DAGENTAPP_ENGINEERING_PACKAGES:STRING=<绝对缓存目录>` 明确指定缓存。新增缓存后重新配置 CMake。无缓存时基础客户端仍可构建，依赖随包工具的检查会报告缺项。
4. CMake 通过 `AgentAppEngineeringTools` 把锁定内容部署到程序旁的 `EngineeringTools`。增量构建可安装新增组件。已有组件的文件缺失、被改动或混入额外内容时，部署停止并保留原文件。替换已有组件版本时使用新的构建目录，避免覆盖正在使用的文件。验收时检查 CTest 清单确实包含 `Agent.Tools.EngineeringSkills`、`Agent.Tools.DotNetCpp`、`Agent.Tools.AssetWeb` 和 `Agent.Execution.NativeEngineering`。

完整 ARM64 缓存包括 FFmpeg 和 FFprobe、WABT 1.0.42、Khronos glTF Validator、DirectXTex、ILSpyCmd、NETStandard.Library 2.0.3、Microsoft.NETCore.Platforms 1.1.0、LLVM 编译器及资源头文件。WABT 使用上游 Windows x64 构建。具体来源和固定摘要见 [deploy.py](deploy.py)。`EngineeringTools/nuget` 中的两个包只覆盖基础引用，其他项目依赖需从获准的本地源提供。

Windows ARM64 和 x64 均使用 [ILSpyCmd 11.3.0.10298](https://www.nuget.org/packages/ilspycmd/11.3.0.10298) 指定的通用包 `ilspycmd.any.11.3.0.10298.nupkg`。它需要 .NET 10 运行时。部署程序检查包摘要、版本、MIT 许可、运行依赖与整个文件集合，将 49 个文件和上游许可证安装到 `EngineeringTools/ilspycmd/`，保留 `runtimes/win/` 下的专用依赖。技能通过受控的 `dotnet.exe` 调用同目录入口 `ilspycmd.dll`，加 `--disable-updatecheck` 关闭自动更新检查。无需安装全局工具。

核对该目录时，按文件相对路径区分大小写升序排列，使用 `/` 分隔。依次将每个路径的 UTF-8 字节、一个零字节和文件 SHA-256 的 32 字节原始值送入同一 SHA-256 计算器，结果必须与 `ILSPY_TREE_SHA256` 相符。仅用于已获授权的普通托管库。生成的工程仍需单独核对引用、编译和验证。

以下命令只核对安装结果。将 `$app` 指向实际构建目录中的可执行文件。x64 构建使用 `--arch x64` 并省略 ARM64 LLVM 选项。

```powershell
& $python -I -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --app $app --verify --with-llvm
```

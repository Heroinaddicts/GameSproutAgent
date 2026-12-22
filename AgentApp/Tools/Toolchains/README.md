# 工程技能和 Windows 工具包

会话通过 Codex 的 `skills/extraRoots/set` 读取程序旁的 `AgentSkills`，用 `skills/list` 查询可用技能。每个技能包含说明和脚本。模型在原生回合里按需要调用命令，沿用当前项目、工作目录、审批与沙箱。REA 的[文件分析和指南](../REA/README.md)另有入口，不把这些脚本计入 REA 官方工具数。

| 技能 | 能验证什么 | 需要注意 |
| --- | --- | --- |
| [.NET](../Skills/dotnet-engineering/SKILL.md) | 目标框架、离线依赖、MSBuild、Roslyn 诊断、公共 API 兼容性、VSTest 和 REA 托管资料准备 | 构建和测试会执行工程代码。只对可信且获准的工程执行。准备方法导入资料使用微软 ILDasm 与 REA，接口核对需已有的完整原生观察记录。 |
| [C++](../Skills/cpp-engineering/SKILL.md) | VS、Ninja、CMake、CTest、Clang 语法与格式检查 | 工程仍需对应平台的 SDK 和编译环境。空测试集不能证明通过。 |
| [资产](../Skills/asset-engineering/SKILL.md) | glTF、GLB、DDS、图像、媒体、着色器、平台包和常见数据格式 | glTF 和 GLB 可核对内嵌资源及项目内的本地依赖。拒绝外部路径和远程 URI。媒体只读元数据。 |
| [Web 和移动端](../Skills/web-engineering/SKILL.md) | JS、TS 单文件与工程、Wasm、WAT、Python、Java 及 Android 资源 | 单文件检查不保证整个项目能构建，不运行网页、APK 或 Wasm 模块。 |

## 在会话里使用

选中技能并说明要检查的文件、目标框架和允许的操作。可先要求「只执行 probe 并列出缺少的工具」。技能的 `probe` 列出本机工具和随包依赖。只有实际检查结果才能判断样例是否通过。普通消息无需选择技能。技能放在待发消息里时，在新回合加载。

技能从已核验的 `AgentSkills/manifest.json` 读取 `toolchain`。统一入口把选定的程序绝对路径、架构、文件摘要及运行库与目标包目录摘要记录到构建树的 `_prepare/<摘要>.json`。CMake 依摘要核实该输入，部署后各技能再检查本次调用所需的程序和依赖。更换工具或移动安装后请重新运行 `Setup.ps1`。保留清单登记的本机 Python、Visual Studio 2026、Windows SDK、CMake 和 Ninja。x64 使用所选 VS 的 Clang 工具，ARM64 使用锁定 LLVM。不要用 PATH 覆盖。

## 平台依赖

平台原件默认位于 `<Packages>/agent-platform/<arch>`，也可传入 `-PlatformRoot`。离线缓存应包含以下内容。仅在 `Prepare` 或 `Build` 显式指定 `-Fetch` 时补齐可下载的原件。

- [平台工具锁表](platform_tools.py)登记 `aapt2-9.5.3-16666295-windows.jar`、`shaderc-2026.2.tar.gz`、`glslang-16.3.0.tar.gz`、`spirv-tools-1.4.350.1.tar.gz` 和 `spirv-headers-1.4.350.1.tar.gz`。准备时取出 Google 原版 AAPT2 和 NOTICE，并用选定的 MSVC、SDK 和 CMake 从源码构建 glslc 与 spirv-val。结果含许可文件，安装在 `runtime/agent-tools/platform-<摘要前缀>`。
- Android Java 以完整的 SDK `android.jar` 为引导类库。按[首次准备说明](../../../README.md)提供获授权的 `android-35.jar` 和 `AOSP-NOTICE`，或指定 `-AndroidJar` 和 `-AndroidJarSha256`。平台参考文件由使用者自行准备、保留，不随产品分发。Java 使用 `runtime/rea-windows` 的配套 JDK。JS、TypeScript 与 glTF 使用 `runtime/rea` 的配套 Node。
- `net/` 的七件[微软原件](dotnet_distribution.py)解包到 `runtime/agent-tools/<arch>-net`，提供 SDK 10.0.405、.NET 10 运行时、.NET 8.0.34 引用及 Host 包、.NET Standard 2.1 引用、ILDasm 10.0.16。安装无需修改注册表。工程如需其他引用、测试运行时或外部工具，须在获准的离线环境单独备齐。

## 准备可复验的构建

1. [技能部署程序](../Skills/deploy.py)随适配模块构建运行。技能脚本以其中的 `SKILLS` 为准，包含 .NET 批量核对、共享 REA 客户端、平台包与 Web 检查脚本。源目录下缺少或多出脚本时部署失败。应用旁的 `AgentSkills/manifest.json` 记录各文件摘要，清单摘要写入构建目录下的 `AgentSkillsManifest.h`。增加脚本后，构建程序先按已安装清单和原构建摘要核对现有文件，再整体替换技能目录。无需写入用户主目录。
2. 在受控机器上使用[工程包部署程序](deploy.py)准备离线缓存。仅显式执行 `--fetch` 会取回缺失的包。缓存也可以由已核实的本机文件提供。下面是 Windows ARM64 完整工具包示例，含 LLVM 23.1.7，解包需带 `compression.zstd` 的 Python 3.14 或更高版本。

   ```powershell
   $python = 'C:\Program Files\Python315\python.exe'
   $packages = Join-Path $PWD 'build-tools/agent-engineering/arm64'
   & $python -I -S -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --fetch --with-llvm
   if ($LASTEXITCODE) { throw "缓存准备失败" }
   & $python -I -S -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --check-packages --with-llvm
   ```

3. 从仓库根目录按[Windows 统一入口](../../../README.md)准备、构建并验证。完整 Windows 构建需要所有锁定原件和许可证。Visual Studio 与命令行共用 `AgentAppEngineeringTools` 目标。默认原件目录为 `build-tools/agent-engineering/<arch>`，手动配置时可用 `-DAGENTAPP_ENGINEERING_PACKAGES:STRING=<绝对缓存目录>` 指定。构建阶段不会下载，`--fetch` 只补缺失的文件，已有文件摘要不符时会拒绝覆盖。
4. 构建把工具安装到程序旁的 `EngineeringTools`。独立清单 `<构建目录>/Launcher/engineering/<配置>/installed.json` 由部署程序的 `--stamp` 参数生成，记录 `version=1`、`arch`、`root` 绝对目录以及 `files` 中每个相对路径的 SHA-256。已有清单时，部署前先比对旧安装的全部文件。未建记录的目录仅接受内容完整符合当前锁定原件的组件。无变化时复用原目录，不重写记录。新增组件或已登记组件升级时，在同卷独立目录生成完整新树，通过校验后检查文件占用，旧目录和原清单保存在清单旁的 `previous-engineering-*` 目录。发布失败会尝试恢复旧目录。发现污染、缺失或锁定时停止，不强行结束程序，不移除旧组件。异常现场应保留，使用新的隔离构建目录复测。

完整缓存包括 FFmpeg 和 FFprobe、Khronos glTF Validator、DirectXTex、ILSpyCmd、NETStandard.Library 2.0.3、Microsoft.NETCore.Platforms 1.1.0 和下表中的组件。ARM64 另含 LLVM 编译器及资源头文件。来源和固定摘要见 [deploy.py](deploy.py)。`EngineeringTools/nuget` 中的两个包只覆盖基础引用，其他项目依赖需从获准的本地源提供。

| 组件 | `EngineeringTools` 下的安装位置 | 核对内容 |
| --- | --- | --- |
| WABT 1.0.42 | `wabt/bin` | 上游 Windows x64 版的 wasm-validate、wat2wasm、wasm2wat、wasm-objdump。已有 WABT 缺件时请在新构建目录部署。 |
| TypeScript 5.9.3 | `typescript/lib` | 编译器 API 和标准库声明，随包保留版本与许可文件。 |
| Chrome for Testing Headless Shell 159.0.8154.6 | `chromium/chrome-headless-shell.exe` | 对应 REA 配套 Playwright 的 `chromium-headless-shell` 修订 1255。Windows ARM64 和 x64 均使用固定 win64 发行包，保留全部资源、`ABOUT` 与 `LICENSE.headless_shell`。 |
| Microsoft.Direct3D.DXC 1.10.2611.19 | `dxc/bin` | 同一版本的 dxc.exe、dxcompiler.dll 和 dxil.dll，三者均核对目标架构。运行检查要求与主机架构一致。 |
| Microsoft.DotNet.ApiCompat.Tool 11.0.101 | `apicompat` | 完整保留 `tools/net10.0/any` 中的 119 个文件及子目录，另含 LICENSE.txt。需要 .NET 10 运行时。 |
| Apktool 3.0.3 和 JADX headless 0.8.0 | `apktool/apktool.jar` 和 `jadx/jadx.jar` | 两个独立的固定版本文件，供受控平台检查使用。 |

Windows 离线回归还包括 `Agent.Tools.ReaEvidence`、`Agent.Tools.ReaBatch`、`Agent.Tools.Web25`、`Agent.Tools.Assets25` 和 `Agent.Tools.Platforms25`。这些检查使用各自的临时项目及同一个 REA 资源锁，先核对技能包，再检查实际调用结果。

### 浏览器离线包

将 [Chrome Headless Shell win64 原包](https://storage.googleapis.com/chrome-for-testing-public/159.0.8154.6/win64/chrome-headless-shell-win64.zip) 以 `chrome-headless-shell-win64-159.0.8154.6.zip` 存放在选定架构的缓存目录。ZIP 的 SHA-256 必须为 `5db6a6948e6d1299ea3bc87c420d467bf343feae186a316921c930ce02056af5`。部署去掉顶层 `chrome-headless-shell-win64/`，保留 288 个原始文件。已有其他组件时可直接增量构建。已安装的浏览器缺件或受污染时，应在新的隔离目录重新部署。

部署和 Web 技能使用同一套[目录指纹校验](../Skills/dotnet-engineering/scripts/backend.py)，覆盖相对路径、条目类型和文件字节，拒绝链接与额外目录。部署另核对可执行文件和 DLL 的 x64 架构。仅使用程序旁的受控包，不查找系统浏览器、用户配置或 Playwright 全局缓存。[部署回归](../../Tests/CheckChromiumDeployment.py) 校验配套版本并用临时副本测试缺件、篡改和路径污染，不启动浏览器。

### .NET 工程导出

Windows ARM64 和 x64 均使用 [ILSpyCmd 11.3.0.10298](https://www.nuget.org/packages/ilspycmd/11.3.0.10298) 指定的通用包 `ilspycmd.any.11.3.0.10298.nupkg`。它需要 .NET 10 运行时。部署程序检查包摘要、版本、MIT 许可、运行依赖与整个文件集合，将 49 个文件和上游许可证安装到 `EngineeringTools/ilspycmd/`，保留 `runtimes/win/` 下的专用依赖。技能通过受控的 `dotnet.exe` 调用同目录入口 `ilspycmd.dll`，加 `--disable-updatecheck` 关闭自动更新检查。无需安装全局工具。

核对该目录时，按文件相对路径区分大小写升序排列，使用 `/` 分隔。依次将每个路径的 UTF-8 字节、一个零字节和文件 SHA-256 的 32 字节原始值送入同一 SHA-256 计算器，结果必须与 `ILSPY_TREE_SHA256` 相符。仅用于已获授权的普通托管库。生成的工程仍需单独核对引用、编译和验证。

以下命令只核对安装结果。将 `$build` 设为实际构建目录的绝对路径，`$app` 指向其中的 Release 可执行文件。x64 构建使用 `--arch x64` 并省略 ARM64 LLVM 选项。

```powershell
& $python -I -S -B AgentApp/Tools/Toolchains/deploy.py --arch arm64 --packages $packages --app $app --verify --with-llvm `
    --stamp (Join-Path $build 'Launcher/engineering/Release/installed.json')
```

---
name: dotnet-engineering
description: 在 Windows 上检查 .NET SDK、NuGet 和框架依赖，按授权编译 .NET 工程、核对 Roslyn 诊断与公共 API、运行 VSTest，为许可的 C# 库导出工程并离线验证新产物，为 REA 准备方法和互操作声明核对资料。
---

## 范围

只处理用户授权的普通源码工程、自建库及明确获准导出的开源库。MSBuild、NuGet 包、分析器、生成器和测试都能执行工程代码。先核对工程来源及相关目标，只有用户明确要求构建或测试并通过 Codex 原生命令审批后，才执行对应步骤。陌生工程先阅读普通源码和工程声明。不要读取凭据或用户配置，不执行任意脚本，不用于攻防、规避保护、调试注入或设备操作。不要将本技能当作沙箱。

使用受控安装的 Python 3.11+ 绝对路径 `$python` 和本技能 [dotnet.py](scripts/dotnet.py) 的绝对路径 `$check`，在获准工作区根执行。所有输入路径均相对此目录。先探测，不改宿主 PATH 或用户配置。

```powershell
& $python -I -S -B $check probe
```

对照项目的 TargetFramework、global.json 和探测结果。SDK 内的 MSBuild、Roslyn、NuGet、ApiCompat、VSTest 与 Visual Studio 的完整框架工具分开报告。缺 SDK、引用包、对应架构或测试适配器时列出缺项；不要擅自安装、换目标或把探测结果当成验证通过。

## 按需验证

以下是独立入口。保留真实构建输出和退出码。默认 Release，可显式选择 `--config Debug`。

```powershell
& $python -I -S -B $check restore src/Library.csproj
& $python -I -S -B $check dependencies src/Library.csproj
& $python -I -S -B $check build src/Library.csproj --sarif
& $python -I -S -B $check msbuild legacy/Desktop.csproj
& $python -I -S -B $check api src/Library.csproj --baseline baselines/Library.1.0.0.nupkg
& $python -I -S -B $check vstest tests/bin/Release/net10.0/Library.Tests.dll
& $python -I -S -B $check framework-test legacy/bin/Release/Desktop.Tests.dll
```

- `probe` 中的 `netstandard20Feed.ready` 表示配套 `EngineeringTools/nuget` 的两份包已通过摘要核对。还原自动使用该离线源，含 NETStandard.Library 2.0.3 和 Microsoft.NETCore.Platforms 1.1.0。额外依赖可用 `--feed packages` 指定已确认的工作区本地包目录。只使用工作区缓存，不切换到在线源。若依赖不足，给出 NuGet 缺包编号、名称及版本。依赖清单来自 SDK 的 JSON 输出。
- 构建不自动还原。单个 C# 项目可加 `--sarif` 请求 Roslyn SARIF，核对本次是否实际编译并在 `obj/agentapp-dotnet` 下生成报告。多目标或多项目请分开核验，避免诊断文件相互覆盖。传统 .NET Framework 项目可用 `msbuild`。
- `api` 用本次已构建、可打包的项目与同一库的已确认参考包执行 SDK PackageValidation。先核对产物及配置。报告缺失或变更的公开成员，不自动抑制诊断。
- 仅运行明确获准的项目测试产物。核对 VSTest 发现、通过、失败和跳过数量，TRX 在 `obj/agentapp-dotnet/TestResults` 下。零测试、缺适配器或缺运行时应报告未验证。

## 导出 C# 工程并独立验证

先检查 `probe` 的 `ilspycmd.ready` 和 .NET 10 运行时。只在明确获准后用随包 ILSpyCmd 静态导出到项目内新目录。`--references` 可省略，指定时只选已审查的本地 DLL 目录。导出不启动程序集，不自动构建。

```powershell
& $python -I -S -B $check reconstruct Library.dll --output Rebuilt --references dependencies
```

核对返回的 `projects[].project`、导出源码、工程声明及依赖。仅在另有构建授权时，按实际项目路径验证单个普通 `Microsoft.NET.Sdk` C# 工程。可省略 `--feed`，额外包只取自获准的本地目录。拒绝外部导入、自定义构建目标和含构建扩展的包。不要为通过验证自动改写项目或切换目标框架。

```powershell
& $python -I -S -B $check verify-build Rebuilt/Library.csproj --feed packages --output Artifacts
```

验证在新临时目录离线还原和编译。分别报告 `stage`、每个项目的 `sourceFiles`、`restore`、`build`、缺失引用数和 `diagnostics` 中的原生编号与次数。只在 `artifact.verified` 为真时报告 REA 静态核实的程序集名、字节数和 SHA256。`--output` 仅在新目录保留通过核验的主产物，省略时随临时目录清理。编译通过不能证明源码一致或行为等价。

## 为自建程序集准备 REA 资料

只在用户明确授权检查本项目自行编译的程序集并保存资料后执行。先确认所选构建、方法或已有证据，以及有权写入的项目目录。两条命令都只做静态核对，不启动待检程序。输入程序集上限 32 MiB。资料只新建 UTF-8 JSON，上限 4 MiB，不覆盖文件。资料可能包含代码、路径和符号，留在获准目录内。对话仅报告操作、数量、限制和结果，不展示资料正文、路径、地址或备注。

```powershell
& $python -I -S -B $check prepare-import bin/Release/net10.0/Library.dll --method 0x06000001 --output methods.json
& $python -I -S -B $check prepare-observations bin/Release/net10.0/Interop.dll --evidence first.json --evidence second.json --output observations.json
```

- 方法资料需要微软 .NET Framework SDK 中的 ILDasm，先看 `probe` 的 `ildasm`。从当前构建的 REA 方法记录选取 MethodDef 标识，示例编号不可直接照用。多个方法重复 `--method`。脚本在同一份快照上获取 ILDasm 方法文本和 REA 的签名、方法体锁，由 REA 核验。重建文本属于推断。重新编译后重新选取和生成。
- 接口资料每个 `--evidence` 指定已有的一份完整原生 REA 记录，来源仅限 `inspect_macho` 或 `analyze_function`。脚本按原顺序封装原始记录，不启动外部分析器。摘要、留存引用或手写符号表不可用。缺资料时说明尚未核实，不拼造证据。
- 两项都需要应用配套的 Node 和 REA 7.1，缺失或校验失败时请修复配套运行包。命令返回的 `accepted` 只统计接受的资料条数。通过 `rea_inspect` 使用 `import_managed_reconstruction` 或 `verify_managed_native_boundaries`，分别将同一程序集和新建资料用作 `path` 和 `other`。以实际返回的覆盖、冲突和未核实项报告结论。静态资料无法证明运行时行为。

## Windows 互操作声明

在已授权的开源库目录中，将 `$native` 设为随包 [native.py](scripts/native.py) 的绝对路径。先检查工具是否可用，再按本次构建实际声明和原生库导出选择名称。单项只传一次 `--export`，多项可重复指定。

```powershell
& $python -I -S -B $native probe
& $python -I -S -B $native prepare ZstdNet.dll --library libzstd.dll --export ZSTD_compressBound --export ZSTD_maxCLevel --output observations.json
```

将生成的 `native_observations` 文档交给 `rea_inspect`，使用 `view=verify_managed_native_boundaries`、`path=ZstdNet.dll` 和 `other=observations.json`。不要再用 `prepare-observations` 封装同一文件。只做静态核对，不加载或运行待检库。

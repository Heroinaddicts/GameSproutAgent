---
name: dotnet-engineering
description: 在 Windows 上检查 .NET SDK、NuGet 和目标框架依赖，按用户授权编译普通 .NET 或 .NET Framework 源码工程、核对 Roslyn 诊断与公共 API 兼容性、运行 VSTest。
---

## 范围

只处理用户授权的普通源码工程。MSBuild、NuGet 包、分析器、生成器和测试都能执行工程代码。先核对工程来源及相关目标，只有用户明确要求构建或测试并通过 Codex 原生命令审批后，才执行对应步骤。陌生工程先阅读普通源码和工程声明。不要读取凭据或用户配置，不执行任意脚本，不用于逆向、攻防或设备操作。不要将本技能当作沙箱。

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

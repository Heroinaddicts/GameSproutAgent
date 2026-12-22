---
name: cpp-engineering
description: 在 Windows 上检查 C 和 C++ 工程的 CMake、Visual Studio、MSVC、Windows SDK 和 LLVM 工具链，按用户授权配置、编译和运行 CTest，使用 compile_commands.json 核验工程语法、宏及包含目录。
---

只处理获准的普通源码工程。CMake 配置、MSBuild 目标和 CTest 都能执行工程代码。先阅读相关构建声明，核对来源和预期输出。只在用户明确要求且通过 Codex 原生命令审批后运行对应步骤。不执行未审核的外部脚本、不下载依赖或读取凭据。禁止用于攻防、逆向、设备操作或任意命令代理。工程工具不构成安全沙箱。

从获准的工作区根运行，使用受控安装的 Python 3.11+ 绝对路径 `$python` 和本技能 [cpp.py](scripts/cpp.py) 的绝对路径 `$check`。所有工程路径均相对工作区。先看探测结果，确认本机架构和目标一致。按需要选用下列独立命令。

每次执行前，将 `$check` 设为当前已核验技能目录中的脚本绝对路径，在同一条 PowerShell 命令中读取宿主清单并检查解释器。禁止通过环境变量选择工具。路径是数据，勿回显本机目录。

```powershell
$manifest = [IO.Path]::Combine([IO.FileInfo]::new($check).Directory.Parent.Parent.FullName, 'manifest.json')
$entry = (Get-Content -LiteralPath $manifest -Raw -Encoding UTF8 | ConvertFrom-Json).toolchain.files.python
$python = [string]$entry.path
if ($python -notmatch '^[A-Za-z]:[\\/]' -or (Get-FileHash -LiteralPath $python -Algorithm SHA256 -ErrorAction Stop).Hash -ne $entry.sha256) { throw 'Run Setup.ps1' }
& $python -I -S -B $check probe
& $python -I -S -B $check configure . --build-dir out/verify
& $python -I -S -B $check build out/verify
& $python -I -S -B $check tests out/verify
& $python -I -S -B $check test out/verify
& $python -I -S -B $check msbuild app/Library.vcxproj
& $python -I -S -B $check format-check src/library.cpp
& $python -I -S -B $check tidy src/library.cpp
& $python -I -S -B $check syntax src/library.cpp
& $python -I -S -B $check configure . --generator ninja --build-dir out/ninja
& $python -I -S -B $check syntax src/library.c --compile-commands out/ninja/compile_commands.json
& $python -I -S -B $check tidy src/library.cpp --compile-commands out/ninja/compile_commands.json
```

- 配置使用独立的空生成目录。默认使用匹配的 Visual Studio 生成器与本机目标，`--generator ninja` 使用受控的 Ninja 和 MSVC。默认 Release，Debug 用 `--config Debug`，各步保持一致。不要修改已有构建树、改全局 PATH 或用不同工具链覆盖缓存。
- `tests` 用 CTest 导出 JSON 清单。`test` 才会执行测试，保留实际退出状态、失败输出和跳过数。零测试不算通过。已有 VS 工程可用 `msbuild` 编译。
- `format-check` 只检查格式。`tidy` 用 clang-tidy 检查空指针写法和冗余表达，保留警告，不改文件。`syntax` 需要 clang 编译器。语言优先采用编译记录中的 `-x`、`/TC` 或 `/TP`。未指定时，`clang++`、`g++` 和 `c++` 驱动按 C++ 处理，其他情况按文件扩展名判断。缺省标准分别为 C17 和 C++20。
- Ninja 配置会生成 `compile_commands.json`。可用 `--compile-commands` 指定项目内的数据库。只接受该翻译单元唯一的一条 `arguments` 或 Windows `command` 记录。用受控前端检查实际声明的语言、标准、普通宏和项目内包含目录。数据库中的编译器和命令不会被执行。遇到不支持的参数、响应文件、插件、越界路径或多个配置时报告限制，勿擅自执行原命令。语法检查无法验证链接和运行行为。
- Windows ARM64 的 LLVM 随包放在 `AgentSkills` 同级的 `EngineeringTools/llvm`。探测结果 `llvmPackage` 指明已核验的包位置。`syntax` 优先使用该包的 Clang 和资源头。Windows x64 使用准备时查验的 VS Clang。包损坏时停止检查并报告，勿另找程序代替。缺少组件时列明缺项和受影响的验证。

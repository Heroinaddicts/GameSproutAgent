---
name: cpp-engineering
description: 在 Windows 上检查 C++ 工程的 CMake、Visual Studio、MSVC、Windows SDK 和 LLVM 工具链，按用户授权配置、编译和运行 CTest，核实实际生成器、架构与诊断。
---

只处理获准的普通源码工程。CMake 配置、MSBuild 目标和 CTest 都能执行工程代码。先阅读相关构建声明，核对来源和预期输出。只在用户明确要求且通过 Codex 原生命令审批后运行对应步骤。不执行未审核的外部脚本、不下载依赖或读取凭据。禁止用于攻防、逆向、设备操作或任意命令代理。工程工具不构成安全沙箱。

从获准的工作区根运行，使用受控安装的 Python 3.11+ 绝对路径 `$python` 和本技能 [cpp.py](scripts/cpp.py) 的绝对路径 `$check`。所有工程路径均相对工作区。先看探测结果，确认本机架构和目标一致。按需要选用下列独立命令。

```powershell
& $python -I -S -B $check probe
& $python -I -S -B $check configure . --build-dir out/verify
& $python -I -S -B $check build out/verify
& $python -I -S -B $check tests out/verify
& $python -I -S -B $check test out/verify
& $python -I -S -B $check msbuild app/Library.vcxproj
& $python -I -S -B $check format-check src/library.cpp
& $python -I -S -B $check tidy src/library.cpp
& $python -I -S -B $check syntax src/library.cpp
```

- 配置使用独立的空生成目录。默认使用匹配的 Visual Studio 生成器与本机目标，`--generator ninja` 使用受控的 Ninja 和 MSVC。默认 Release，Debug 用 `--config Debug`，各步保持一致。不要修改已有构建树、改全局 PATH 或用不同工具链覆盖缓存。
- `tests` 用 CTest 导出 JSON 清单。`test` 才会执行测试，保留实际退出状态、失败输出和跳过数。零测试不算通过。已有 VS 工程可用 `msbuild` 编译。
- `format-check` 只检查格式。`tidy` 用 clang-tidy 检查空指针写法和冗余表达，保留警告，不改文件。`syntax` 需要 clang 编译器。后两项按 C++20 检查独立翻译单元，若依赖项目专用宏、生成头或外部库，应核对真实构建结果。
- Windows ARM64 的可选 LLVM 随包放在 `AgentSkills` 同级的 `EngineeringTools/llvm`。探测结果 `llvmPackage` 指明已核验的包位置。`syntax` 优先使用该包的 Clang 和资源头。包不存在时可使用受控机器安装的 Clang。包损坏时停止检查并报告，勿另找程序代替。缺少组件时列明缺项和受影响的验证。

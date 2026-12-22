# AgentApp

AgentApp 是使用 GameSproutCodex App Server 的 Qt 客户端。使用方式见[原生开发流程](Documents/AgentApp原生开发流程.md)，开发前读[分工与验收](Documents/AgentApp开发组分工.md)和[当前架构](Documents/AgentApp当前架构.md)。

## 第一次在 Windows 准备

在仓库根目录使用 64 位 PowerShell 5.1 或更高版本。先执行 `.\Setup.ps1`。默认 `Check` 只读、离线，汇总检测结果。标为 `source` 的项目仅证明指定来源通过检查，`installation` 才表示已核验实际安装。`PENDING` 表示尚待准备。未初始化、提交不匹配或有本地修改的子模块会阻止构建。脚本不会重置已有源码、修改用户设置或从 PATH 猜测工具位置。

| 先安装的工具 | 检查要点 |
| --- | --- |
| Git for Windows | 全机安装或用 `-Git` 指定程序。需要主仓及递归子模块完整检出，单独的源码 ZIP 不含提交证据。 |
| CPython | Windows ARM64 使用原生 ARM64 3.14+，含 LLVM 解包所需的 `compression.zstd`。x64 使用 x64 3.11+。支持全机注册解释器或 `-Python` 指定程序。 |
| Visual Studio 2026 | 在 Visual Studio Installer 选「使用 C++ 的桌面开发」、MSBuild、目标架构的 MSVC 编译器和 CRT、Windows SDK。还需 C++ CMake 工具提供的 Ninja，也可用 `-Ninja` 指定受控的 ninja.exe。x64 另装 VS 的 C++ Clang 工具，确保实例内有 clang、clang-cl、clang-format 与 clang-tidy。ARM64 工程技能使用配套 LLVM。可用 `-VisualStudio` 指定实例根目录。 |
| CMake 与 CTest | 需支持 `Visual Studio 18 2026` 生成器，两者同目录。可用 `-CMake` 指定 cmake.exe。 |
| Qt 6 MSVC | 安装目标架构的 Core、Gui、Widgets、Concurrent 模块、平台插件及开发工具。可用 `-Qt` 指向含 `lib/cmake/Qt6` 的前缀。 |
| Codex 来源 | 选择可信构建机的完整 Release 包，或准备下文的 Rust 工具链。ARM64 源码构建另需配套 clang-cl，可在 VS 安装器中添加 LLVM。 |

`-Arch arm64` 和 `-Arch x64` 各自在对应架构的 Windows 上运行。目标架构、解释器、Qt 和编译工具须一致。示例路径按实际安装替换，脚本路径参数均使用本机绝对路径。以下子模块命令会从配置的远端取得缺失对象，仅在允许联网且确认没有未保存的子模块工作时使用。

```powershell
$git = 'C:\Program Files\Git\cmd\git.exe'
& $git submodule update --init --recursive
if ($LASTEXITCODE) { throw '请检查子模块地址和访问权限' }
& $git submodule status --recursive
.\Setup.ps1 -Mode Check -Arch arm64 -Git $git
```

**独立验证时**，先在新目录检出要验收的主仓提交和它登记的两个子模块。联网环境可用 `& $git clone --recurse-submodules $trustedRemote D:\agent-verify`，离线环境应交付同一版本的完整检出树。另选缓存和构建目录，保留正式安装与正在使用的应用。不要把运行中的程序目录作为离线依赖来源。

## 选择一种准备方式

**已有完整离线包。** 从可信构建机取得下表中的原件和 Foundation 依赖树的独立 SHA-256。缓存根由 `-Packages` 指定，默认是仓库下的 `build-tools`。可以把 Codex 的 `codex-runtime` 放在缓存之外，`-ReleasePackage` 指向其目录，需包含原始 `manifest.json`、全部程序和与主仓锁定的 gitlink 一致的 Release 记录。整包核验不能替代对交付来源的信任。

| 缓存根下的相对路径 | 内容 |
| --- | --- |
| `agent-foundation/deps/vcpkg/installed/<arch>-windows` | 对应锁定版本的完整 triplet 树。用 `-FoundationDeps` 可另指定含 `vcpkg` 的目录。 |
| `rea/<arch>` | [安装器](AgentApp/Tools/REA/install.py)指定的 node.exe 和 rea-agents-7.1.0.tgz。 |
| `rea-windows/` | [Windows 后端](AgentApp/Tools/REA/windows_backend.py)指定的 x64 Node、JDK 和 Ghidra 原包。两个 Node 必须分开存放。 |
| `agent-engineering/<arch>/` | [工程包与许可证](AgentApp/Tools/Toolchains/README.md)，ARM64 完整模式含 LLVM。 |
| `agent-platform/<arch>/` | [固定原件](AgentApp/Tools/Toolchains/platform_tools.py)包括 Google AAPT2 原版 Windows JAR、shaderc、glslang、SPIRV-Tools 和 SPIRV-Headers 四份源码包，以及下文单独授权的 Android 参考文件。`-PlatformRoot` 可另指定此目录。 |
| `agent-platform/<arch>/net/` | [微软离线原件](AgentApp/Tools/Toolchains/dotnet_distribution.py)包括 .NET SDK 10.0.405 ZIP、.NET 8.0.34 的三种引用包和目标架构的 Host 包、.NET Standard 2.1 引用包、ILDasm 10.0.16。 |
| `rust/toolchain`、`rust/cargo` | 仅源码构建需要，分别为真实工具链和独立 Cargo 缓存。 |

**先准备已获授权的 Android 平台参考文件。** 在平台目录放入原始 [API 35 android.jar](https://android.googlesource.com/platform/prebuilts/sdk/+/3af7c93524be6f51e092b87b17f009f13ee98b43/35/public/android.jar) 和 [NOTICE](https://android.googlesource.com/platform/prebuilts/sdk/+/3af7c93524be6f51e092b87b17f009f13ee98b43/NOTICE)，分别命名为 `android-35.jar` 和 `AOSP-NOTICE`。也可在每次调用时指定 `-AndroidJar D:\authorized\android-35\android.jar -AndroidJarSha256 $trustedDigest`，提供完整的 API 35 或更高版本及独立核实的 SHA-256。即使启用 `-Fetch`，脚本也不会代为接受条款、下载或分发 Android SDK。运行 Android 检查时需要保留原 JAR 的位置。

在可信准备机成功准备后，执行 `.\Setup.ps1 -FoundationHashOnly -Arch arm64 -Packages D:\agent-packages`，通过独立可信渠道交付输出的摘要。它绑定 vcpkg 提交、triplet、目录结构、文件名和内容。接收端不要用待核验的副本给自己签发摘要。已由 Foundation 在本机完整准备的 vcpkg 也可直接核对其锁定提交、工作区及安装状态。

```powershell
$offline = @{
    Arch = 'arm64'
    Packages = 'D:\agent-packages'
    ReleasePackage = 'D:\verified-release\codex-runtime'
    FoundationSha256 = (Read-Host '请输入准备机另行提供的 Foundation SHA-256')
}
.\Setup.ps1 -Mode Check @offline
if ($LASTEXITCODE) { throw '请先补齐离线依赖' }
.\Setup.ps1 -Mode Build @offline
if ($LASTEXITCODE) { throw 'Release 构建失败' }
```

只有已部署的 REA 运行包时，可加 `-ReaSource D:\verified\rea` 和 `-BackendSource D:\verified\rea-windows` 分别替代对应原包。安装器核验来源、隔离副本及目标，不会把其它缓存文件带入。

`-ReleasePackage` 是候选来源。若当前目录已有同一锁定提交和目标的完整 Codex，原生部署会复用已验证的安装。`Check` 会核对实际安装、构建记录和已构建宿主内嵌的清单摘要。`[DIFFERENT]` 表示所选包与实际使用的包不同，并区分程序字节不同或只有清单不同。要使用候选包，请指定新的 `-BuildDir` 并重新构建。

**允许联网准备。** 仅在 `Prepare` 或 `Build` 显式添加 `-Fetch` 时，仓库脚本才准备缺件。首次使用专用空缓存，Foundation 调用自身 CMake 在全新目录初始化锁定 vcpkg。已有不完整或被更改的输入会被拒绝，可另选新的 `-Packages`。已有可信 Codex 包时直接使用下面的命令，无需 Rust。

```powershell
.\Setup.ps1 -Mode Build -Fetch -Arch arm64 -Packages D:\agent-packages -ReleasePackage D:\verified-release\codex-runtime
```

**从锁定源码构建 Codex。** 用已核实的 rustup 绝对路径安装 [Rust 锁定版本](codex_source/codex-rs/rust-toolchain.toml)，不切换默认工具链。示例适用于采用默认 rustup 目录的 ARM64 主机，x64 主机将目标三元组换成 `x86_64-pc-windows-msvc`。已有真实工具链时可跳过安装命令。传入的目录应直接含 `bin/cargo.exe`、`bin/rustc.exe` 及对应标准库。

```powershell
$homeDir = [Environment]::GetFolderPath('UserProfile')
$rustup = Join-Path $homeDir '.cargo\bin\rustup.exe'
$toolchain = '1.99.1-aarch64-pc-windows-msvc'
& $rustup toolchain install $toolchain --profile minimal --no-self-update
if ($LASTEXITCODE) { throw '请检查真实 Rust 工具链安装位置' }
$rust = Join-Path $homeDir ".rustup\toolchains\$toolchain"
.\Setup.ps1 -Mode Build -Fetch -Arch arm64 -Packages D:\agent-packages -RustToolchain $rust
```

离线源码构建去掉 `-Fetch`，用 `-CargoHome` 指定已备好锁定依赖的独立目录，或用 `-CargoConfig` 传入[受控离线依赖源](AgentApp/Tools/Codex/README.md)。预检只核实可见的工具、来源与配置，所有 Cargo 依赖能否解析由离线构建最终确认。离线参数控制工具下载，不能隔离不可信的第三方构建脚本。仅构建可信源码。

## 打开解决方案和验收

`Prepare` 先构建 Foundation SDK、准备 REA、生成 VS 解决方案并执行 Codex 和工程包部署目标。`Build` 完成整个 Release 构建。两种模式共用 `windows-arm64` 或 `windows-x64` 预设，默认打开 `AgentApp/build/AgentApp.slnx`。用 `-BuildDir` 指定其它目录时，必须位于当前检出树内，以便运行时找到根目录下的 `runtime/rea` 和 `runtime/rea-windows`。不同架构使用不同目录。不要指向使用中的安装目录。需要调试 SDK 时加 `-WithDebugSDK`。内部的 `_prepare` 和 `_foundation` 由脚本独占，避免在其中保存个人文件。

首次配置通过 `Setup.ps1` 生成[工程技能工具清单](AgentApp/Tools/Toolchains/README.md)。运行工程技能时需保留已登记的 Python、对应的开发工具以及仓库下的 `runtime/agent-tools`、`runtime/rea` 和 `runtime/rea-windows`。脚本不搜索 Unity、系统 Node、Java 或 .NET 安装。工具位置或版本变化后，用统一入口重新核验和构建。

**完整 Windows Release 验收**还需要 `-TestCodexAlternate`，传入另一套同一锁定提交、同一目标架构且实际程序字节不同的完整 Release。只改清单不能用于换包验证。普通构建可省略该参数。以下示例沿用上文的离线配置，先验证实际安装与完整注册清单，再逐项核对本次 JUnit。

```powershell
$alternate = 'D:\verified-alternate\codex-runtime'
.\Setup.ps1 -Mode Build @offline -TestCodexAlternate $alternate
if ($LASTEXITCODE) { throw '验收构建失败' }
.\Setup.ps1 -Mode Check @offline -TestCodexAlternate $alternate
if ($LASTEXITCODE) { throw '安装或来源核验失败' }
$build = (Resolve-Path -LiteralPath 'AgentApp/build').Path
$manifest = Join-Path $build 'bin/Release/AgentSkills/manifest.json'
$tools = (Get-Content -Raw -LiteralPath $manifest -Encoding UTF8 | ConvertFrom-Json).toolchain.files
$python = $tools.python.path
$ctest = $tools.ctest.path
$audit = 'AgentApp/Tests/CheckWindowsRelease.py'
$xml = Join-Path $build ("release-" + [guid]::NewGuid().ToString('N') + ".xml")
& $python -I -S -B $audit --build $build --ctest $ctest
if ($LASTEXITCODE) { throw 'Release 测试注册不完整' }
& $ctest --test-dir $build -C Release --no-tests=error --output-on-failure --output-junit $xml
$failed = $LASTEXITCODE
& $python -I -S -B $audit --build $build --ctest $ctest --junit $xml
if ($failed -or $LASTEXITCODE) { throw '请核对未执行、跳过、禁用或失败的测试' }
```

验收结束后，保留本次 JUnit 与 `Testing/Temporary/LastTest.log`，对比测试前后的隔离样本目录、`_prepare` 临时目录和 `bin/Release` 下的暂存项。失败现场应留给对应岗位排查，工程包更新归档单独保留在构建记录旁。测试宿主 `AgentAppTestHost` 仅供隔离验收，不能随正式应用发布。部署注意事项见[配套运行包流程](AgentApp/Tools/Codex/README.md)和[插件开发规范](Documents/AgentApp插件开发规范.md)。

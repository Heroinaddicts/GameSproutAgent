# 给 AgentApp 部署 GameSproutCodex

AgentApp Release 只接受由 Cargo `release` 配置构建、能核对到主仓锁定提交的运行包。`dev-small`、`dev` 等开发配置仅供 Debug 使用。更新内核时从主仓根目录操作。macOS 见下节，PowerShell 示例使用 Windows ARM64 构建树。

## macOS 部署和核验

在装配 AgentApp 的同一份 CMake 配置中选择单一架构。Apple Silicon 使用 `-DCMAKE_OSX_ARCHITECTURES=arm64`，对应 `--arch arm64` 和 `aarch64-apple-darwin`。Intel 对应 `x86_64` 和 `x86_64-apple-darwin`，需要单独构建和验收。Release 直接调用脚本时必须提供 `--arch`，显式 `--target` 必须与其一致。

1. 用 `/usr/bin/git ls-tree HEAD -- codex_source` 核对主仓锁定的提交。源码构建前后均检查子模块仓库根目录、HEAD 和工作区，包含未跟踪文件。只暂存主仓指针不会改变构建来源。
2. 按下表指定构建工具绝对路径。macOS 默认 Rust 工具是 `build-tools/rust/toolchain/bin/cargo` 和同目录的 `rustc`。安装 Xcode Command Line Tools 后确认 `/usr/bin` 下的 `clang`、`clang++`、`ar`、`make`、`xcrun` 可执行。CMake 目标自动传入自身路径，直接从源码部署时可用 `--cmake` 指定绝对路径。不要改 PATH、Git 或 Cargo 环境切换工具。构建、部署与验收脚本使用 `Python3_EXECUTABLE`，macOS 默认为 `/usr/bin/python3`。应用包不分发 Python。Qt、Node 和 REA 的准备与核验见 [macOS 发布输入](../../CMake/MacDependencies.md)。
3. 配置 `-DCMAKE_BUILD_TYPE=Release` 后构建 `AgentApp`，其前置目标 `AgentAppCodexRelease` 会先核验本机已有运行包。缺包时从锁定源码构建，或用 `AGENTAPP_CODEX_RELEASE_PACKAGE` 指向同提交同架构的完整正式包。来源校验失败时先排查诊断。禁止复制单个程序、修改清单或手写 `CodexManifest.h`。
4. 部署脚本检查宿主和 `codex` 的 64 位单架构 Mach-O 可执行文件头、CPU、加载命令边界及 macOS 平台标记，拒绝通用二进制、动态库和其他 Apple 平台的产物。平铺构建的 `codex-runtime` 位于宿主同级。装配正式应用时，`--from-dir` 将整包按原始字节部署到 `Contents/Resources/codex-runtime`，随应用签名密封。请勿在生成清单后单独重新签名或改写 `codex`。
5. 对正式应用，`--from-dir` 和 `--verify` 均使用 `--app` 指定的真实路径 `<名称>.app/Contents/MacOS/AgentApp` 定位上述唯一资源目录。应用移动或改名后仍须使用真实路径。拒绝链接和残缺的运行包，缺包时不会回退到 `Contents/MacOS/codex-runtime`。

以下示例在仓库根目录运行。`app` 使用装配完成的应用路径，`ctest` 与构建所用 CMake 同目录。`python` 应与构建时的 `Python3_EXECUTABLE` 一致。测试树须开启 `BUILD_TESTING`，正式包使用独立的非测试构建树。

```sh
app="/绝对路径/AgentApp.app/Contents/MacOS/AgentApp"
ctest="/绝对路径/ctest"
python="/usr/bin/python3"
"$python" -I -B AgentApp/Tools/Codex/deploy.py \
  --config Release --arch arm64 --app "$app" --git /usr/bin/git --verify
"$app" --verify-codex-runtime
"$ctest" --test-dir AgentApp/build -C Release --no-tests=error --output-on-failure \
  -R '^Agent[.](Tests[.](CodexDeployment|ReleaseRuntime)|Execution[.]CodexExecutable)$'
```

`--verify` 核对主仓提交、逐程序构建记录和磁盘摘要，`--verify-codex-runtime` 再核对编入正式宿主的清单摘要。`Agent.Tests.CodexDeployment` 将同提交的两份隔离构建交给 Qt 校验器，要求原配通过、互换拒绝。正式应用验收也要在隔离副本中验证缺包、污染环境、同提交换包被拒、恢复原包成功。专项检查后仍需运行 Release 全量离线验收并核对跳过项。

## 正常更新

1. 确认主仓 HEAD 中的 `codex_source` 指针已指向要交付的 GameSproutCodex 提交。拉取主仓后，先保存子模块中已有的本地工作，再按以下命令同步。维护私有分支和合并上游见 [GameSproutCodex 维护指南](../../../codex_source/GAMESPROUT.md)。
2. 按[Windows 准备说明](../../../README.md)准备所选平台的 Git、CPython、VS、Windows SDK、Qt、Foundation 和工程包。使用源码构建时，核对 `codex_source/codex-rs/rust-toolchain.toml`，把真实工具链目录传给 `-RustToolchain`。使用预编译包时，`-ReleasePackage` 指向可信的完整 `codex-runtime`。选择独立目录，避免替换使用中的文件。正式宿主和部署脚本均忽略 `AGENTAPP_CODEX_EXE`。
3. 确认 VS 实际打开的解决方案目录。下文使用默认 `AgentApp/build/AgentApp.slnx` 和 ARM64 Release，`$offline` 采用根目录说明中核实过的离线参数。增量构建先验证宿主旁的正式包，匹配时直接复用，无需再次调用 Cargo。下方更新子模块的操作可能需要访问远端，完全离线时使用已经配套检出的源码。

```powershell
$git = 'C:\Program Files\Git\cmd\git.exe'
& $git submodule update --init --recursive
if ($LASTEXITCODE) { throw '子模块更新失败' }
& $git submodule status --recursive
.\Setup.ps1 -Mode Check @offline
if ($LASTEXITCODE) { throw '请区分来源缺损和已有安装需要更新' }
.\Setup.ps1 -Mode Build @offline
if ($LASTEXITCODE) { throw 'Release 构建失败' }
$dir = (Resolve-Path -LiteralPath 'AgentApp/build').Path
$cmake = 'C:\Program Files\CMake\bin\cmake.exe'
$ctest = Join-Path (Split-Path -Parent $cmake) 'ctest.exe'
```

[构建目标](../../Launcher/CMakeLists.txt)把 `AgentAppCodexRelease` 设为宿主前置依赖。直接构建 `AgentApp`、增量构建、禁用 `BUILD_TESTING` 时仍会执行。单配置生成器在配置时指定 `-DCMAKE_BUILD_TYPE=Release`。自定义 `AGENTAPP_BIN_DIR` 时，检查使用实际输出目录。

- Cargo 缓存默认在构建树的 `codex-release-target`，可用 `-DAGENTAPP_CODEX_TARGET_DIR=<独立目录>` 设置。更新时复用同一目录，避免逐版本保存整套中间文件。
- Windows 上由 VS 平台决定 Rust 目标及程序的 PE 机器类型。ARM64 对应 `aarch64-pc-windows-msvc`，x64 对应 `x86_64-pc-windows-msvc`。直接调用部署脚本时，Windows Release 必须提供 `--arch`。不要调整系统 PATH、`CARGO_BUILD_TARGET` 或用户级 Cargo 配置来切换构建。
- 缺件、文件被替换、清单缺失或格式不符时会停止，保留原目录供排查。首次切换到新流程时，把缺少构建记录的旧 `codex-runtime` 单独保留，再运行正常构建。不要给旧文件补写 Release 标签。

## 配置构建工具和来源包

VS 和命令行共用当前构建树的 CMake 缓存。Windows 默认使用已注册的 CPython、受控位置的 Git 和仓库下的 Rust 工具。如需更换位置，显式指定绝对路径。

| CMake 选项 | 部署参数 | 用途 |
|---|---|---|
| `AGENTAPP_CODEX_OFFLINE` | `--offline` | Windows 预设默认开启，Cargo 的 metadata 和 build 均禁用联网取依赖。仅在明确允许联网准备时使用根脚本的 `-Fetch`。 |
| `CMAKE_COMMAND`、`CMAKE_GENERATOR_INSTANCE`、`CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION` | `--cmake`、`--visual-studio`、`--windows-sdk-version` | 使用当前解决方案的工具实例和 SDK 版本。 |
| `Python3_EXECUTABLE` | 调用脚本的解释器 | Python 可执行文件 |
| `AGENTAPP_CODEX_GIT` | `--git` | 核对主仓及子模块的 Git 程序 |
| `AGENTAPP_CODEX_CARGO` | `--cargo` | 默认使用 `build-tools/rust/toolchain/bin/cargo.exe` |
| `AGENTAPP_CODEX_RUSTC` | `--rustc` | 默认使用同一工具链下的 `rustc.exe` |
| `AGENTAPP_CODEX_CARGO_HOME` | `--cargo-home` | 默认使用仓库下的 `build-tools/rust/cargo` |
| `AGENTAPP_CODEX_CARGO_CONFIG` | `--cargo-config` | 显式依赖源配置文件 |
| `AGENTAPP_CODEX_RELEASE_PACKAGE` | `--release-package` | 完整的正式 `codex-runtime` 来源目录 |

若需要安装且未指定来源包，部署脚本从锁定的源码构建。也可以在首次链接前从可信构建树调入同一提交和架构的正式包。指定的来源包不符合要求时会报错并停止。下面是一次性调入的示例，完成后清空来源选项，避免下次升级仍然指向旧包。

```powershell
$package = (Resolve-Path -LiteralPath "D:/verified-release/codex-runtime").Path
& $cmake -S AgentApp -B $dir "-DAGENTAPP_CODEX_RELEASE_PACKAGE:PATH=$package"
if ($LASTEXITCODE) { throw "配置来源包失败" }
& $cmake --build $dir --config Release
if ($LASTEXITCODE) { throw "首次构建失败" }
& $cmake -S AgentApp -B $dir "-DAGENTAPP_CODEX_RELEASE_PACKAGE:PATH="
if ($LASTEXITCODE) { throw "清除来源设置失败" }
```

若两个宿主同时报告缺少 `CodexManifest.h`，请在 VS 的“输出”窗口查找 `AgentAppCodexRelease` 的第一条错误。按提示核对工具、路径或来源包，再重新生成同一解决方案。清单头文件由校验成功的部署步骤生成，禁止手工创建。

## 运行包与宿主一起发布

Release 构建把已验证的原始清单的 SHA-256 编入宿主。在 Windows 上还会逐个检查程序的 PE 架构与构建目标是否一致。清单内容发生变化时必须重新构建宿主，再成套发布。单独调入预编译包后也需执行这一步。发布构建使用独立目录并关闭 `BUILD_TESTING`，不分发测试宿主、测试驱动和模拟程序。

macOS 正式应用只使用 `Contents/Resources/codex-runtime`，平铺宿主与其他平台使用宿主同级的 `codex-runtime`。每次启动内核前，后台核对 Release 清单与编入宿主的摘要，检查文件集合和每个程序的 SHA-256。缺失、损坏、替换或版本不一致时停止启动，恢复同一构建的完整宿主与运行包后再试。不要通过改环境变量、修改清单或复制单个程序修复。

## 验收

先按[Windows 全量验收步骤](../../../README.md#打开解决方案和验收)核对注册清单和本次 JUnit，按[验收边界](../../../Documents/AgentApp当前架构.md#验收边界)使用 `Release` 配置完成离线验收，核对计划、实际执行数、失败及跳过项。以下命令仅用于快速定位安装问题。

```powershell
& $ctest --test-dir $dir -C Release --no-tests=error --output-on-failure -R '^Agent\.(Tests\.(ReleaseRuntime|CodexDeployment)|Execution\.NativeHistoryContract)$'
if ($LASTEXITCODE) { throw "运行包专项验收失败" }
```

`Agent.Tests.ReleaseRuntime` 验证安装在宿主同级的 `codex-runtime`，筛选原生测试时 CTest 也会先运行它。`Agent.Tests.CodexDeployment` 使用隔离夹具验证配置选择、换版及拒绝错包路径。`Agent.Execution.NativeHistoryContract` 通过实际配套程序验证协议。

## 单独构建或调入预编译包

以下示例从测试构建树读取 CMake 已选定的 Python。未启用测试时，直接给 `$python` 赋值为已确认的解释器绝对路径。若已配置自定义 Git 位置，单独调用时也需传入 `--git` 及对应的绝对路径。

```powershell
$app = "$dir/bin/Release/AgentApp.exe"
$plan = & $ctest --test-dir $dir -C Release -R '^Agent[.]Tests[.]ReleaseRuntime$' --show-only=json-v1 | Out-String | ConvertFrom-Json
$check = $plan.tests | Where-Object name -eq 'Agent.Tests.ReleaseRuntime'
if (!$check.command) { throw "未找到 Release 运行包校验命令" }
$python = $check.command[0]
```

从已检出的锁定源码为现有宿主构建时使用 `--build`。也可加 `--target` 显式选择目标、加 `--cargo-config` 指定依赖源。脚本检查子模块状态，根据主仓锁定值向构建进程传入 `STABLE_GIT_COMMIT`，调用 `cargo build --locked --release`，读取 Cargo 的实际输出。单独部署 Debug 时明确指定 `--config Debug --profile dev-small`。

```powershell
& $python -I -B AgentApp/Tools/Codex/deploy.py --app $app --config Release --arch ARM64 --offline --build (Join-Path $dir 'codex-release-target')
```

调入预编译包时，将 `--from-dir` 指向可信构建机生成的完整 `codex-runtime`，包括原始 `manifest.json`。Release 不接受裸 Cargo 目录。手工填写 `--profile` 或 `--source-sha` 不能替代构建记录，也不能改变主仓锁定的版本。

```powershell
& $python -I -B AgentApp/Tools/Codex/deploy.py --app $app --config Release --arch ARM64 --from-dir $package
```

Windows 检查 `codex.exe`、`codex-code-mode-host.exe`、`codex-exec-server.exe`、`codex-command-runner.exe`、`codex-windows-sandbox-setup.exe`，其他平台检查 `codex`。清单记录来源提交、构建配置、目标、Cargo 成功状态、每个程序所属包、优化等级、调试断言、测试标志和 SHA-256。Release 要求所有程序都以优化等级 3 构建，关闭调试断言，且为非测试产物。脚本先在同卷暂存并校验，再替换运行包。整包摘要能发现文件和记录不一致，无法认证第三方构建者的身份。

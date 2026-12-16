# 给 AgentApp 部署 GameSproutCodex

AgentApp Release 只接受由 Cargo `release` 配置构建、能核对到主仓锁定提交的运行包。`dev-small`、`dev` 等开发配置仅供 Debug 使用。更新内核时从主仓根目录操作，使用当前平台的宿主文件名。下文示例使用已配置好的 Windows ARM64 构建树。

## 正常更新

1. 确认主仓 HEAD 中的 `codex_source` 指针已指向要交付的 GameSproutCodex 提交。拉取主仓后，先保存子模块中已有的本地工作，再按以下命令同步。维护私有分支和合并上游见 [GameSproutCodex 维护指南](../../../codex_source/GAMESPROUT.md)。
2. 准备 Git、Python 3.9+、仓库指定的 Rust 工具链及目标平台构建依赖。使用外部 Cargo 配置时需要 Python 3.11+ 解析 TOML。先退出正在使用待替换文件的宿主。正式宿主和部署脚本均忽略 `AGENTAPP_CODEX_EXE`。
3. 正常构建 Release。首次安装或锁定版本变化时，构建会自动准备配套程序。已有包符合要求时只校验并复用，不重复编译 Rust。

```powershell
git submodule sync -- codex_source
git submodule update --init -- codex_source
git submodule status -- codex_source

$dir = "AgentApp/build/arm64"
cmake -S AgentApp -B $dir
if ($LASTEXITCODE) { throw "配置失败" }
cmake --build $dir --config Release
if ($LASTEXITCODE) { throw "Release 构建失败" }
```

[构建目标](../../Launcher/CMakeLists.txt)把 `AgentAppCodexRelease` 设为宿主前置依赖。直接构建 `AgentApp`、增量构建、禁用 `BUILD_TESTING` 时仍会执行。单配置生成器在配置时指定 `-DCMAKE_BUILD_TYPE=Release`。自定义 `AGENTAPP_BIN_DIR` 时，检查使用实际输出目录。

- Cargo 缓存默认在构建树的 `codex-release-target`，可用 `-DAGENTAPP_CODEX_TARGET_DIR=<独立目录>` 设置。更新时复用同一目录，避免逐版本保存整套中间文件。
- 离线依赖已准备好时，可设置 `CARGO_NET_OFFLINE=true`。用 `-DAGENTAPP_CODEX_CARGO_CONFIG=<配置文件>` 指定本机依赖源。用 `CARGO_BUILD_TARGET` 选择 Rust 目标，交叉编译时要与宿主架构一致。Windows ARM64 参见[上游 MSVC 环境准备](../../../codex_source/.github/actions/setup-msvc-env/setup-msvc-env.ps1)。
- 缺件、文件被替换、清单缺失或格式不符时会停止，保留原目录供排查。首次切换到新流程时，把缺少构建记录的旧 `codex-runtime` 单独保留，再运行正常构建。不要给旧文件补写 Release 标签。

## 运行包与宿主一起发布

Release 构建把已验证的原始清单的 SHA-256 编入宿主。在 Windows 上还会逐个检查程序的 PE 架构与构建目标是否一致。清单内容发生变化时必须重新构建宿主，再成套发布。单独调入预编译包后也需执行这一步。发布构建使用独立目录并关闭 `BUILD_TESTING`，不分发测试宿主、测试驱动和模拟程序。

正式宿主只使用应用同级的 `codex-runtime`。每次启动内核前，后台核对 Release 清单与编入宿主的摘要，检查文件集合和每个程序的 SHA-256。缺失、损坏、替换或版本不一致时停止启动，恢复同一构建的完整宿主与运行包后再试。不要通过改环境变量、修改清单或复制单个程序修复。

## 验收

执行[完整离线验收](../../../Documents/AgentApp当前架构.md#并行离线验收)，使用 `Release` 配置，核对计划、实际执行数、失败及跳过项。以下命令仅用于快速定位安装问题。

```powershell
$app = "AgentApp/build/arm64/bin/Release/AgentApp.exe"
python -I -B AgentApp/Tools/Codex/deploy.py --app $app --config Release --verify
if ($LASTEXITCODE) { throw "运行包校验失败" }
ctest --test-dir AgentApp/build/arm64 -C Release --no-tests=error --output-on-failure -R '^Agent\.(Tests\.(ReleaseRuntime|CodexDeployment)|Execution\.NativeHistoryContract)$'
```

`Agent.Tests.ReleaseRuntime` 验证安装在宿主同级的 `codex-runtime`，筛选原生测试时 CTest 也会先运行它。`Agent.Tests.CodexDeployment` 使用隔离夹具验证配置选择、换版及拒绝错包路径。`Agent.Execution.NativeHistoryContract` 通过实际配套程序验证协议。

## 单独构建或调入预编译包

从已检出的锁定源码为现有宿主构建时使用 `--build`。也可加 `--target` 显式选择目标、加 `--cargo-config` 指定依赖源。脚本检查子模块状态，设置 `STABLE_GIT_COMMIT`，调用 `cargo build --locked --release`，读取 Cargo 的实际输出。单独部署 Debug 时明确指定 `--config Debug --profile dev-small`。

```powershell
python -I -B AgentApp/Tools/Codex/deploy.py --app $app --config Release --build AgentApp/build/arm64/codex-release-target
```

调入预编译包时，将 `--from-dir` 指向可信构建机生成的完整 `codex-runtime`，包括原始 `manifest.json`。Release 不接受裸 Cargo 目录。手工填写 `--profile` 或 `--source-sha` 不能替代构建记录，也不能改变主仓锁定的版本。

```powershell
python -I -B AgentApp/Tools/Codex/deploy.py --app $app --config Release --from-dir runtime/stage/codex-runtime
```

Windows 检查 `codex.exe`、`codex-code-mode-host.exe`、`codex-exec-server.exe`、`codex-command-runner.exe`、`codex-windows-sandbox-setup.exe`，其他平台检查 `codex`。清单记录来源提交、构建配置、目标、Cargo 成功状态、每个程序所属包、优化等级、调试断言、测试标志和 SHA-256。Release 要求所有程序都以优化等级 3 构建，关闭调试断言，且为非测试产物。脚本先在同卷暂存并校验，再替换运行包。整包摘要能发现文件和记录不一致，无法认证第三方构建者的身份。

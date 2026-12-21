# AgentApp 在 Apple Silicon 上的装配与验收

从仓库根目录执行。主仓、Foundation 和 GameSproutCodex 必须属于同一候选。切换版本前，先确认两个子模块没有未提交的工作，再按主仓指针检出。构建使用 arm64 工具链。本机验收覆盖 Apple Silicon 和当前受控的虚拟化组件，不能据此判定 Intel、较旧 macOS、Developer ID 签名或公证已通过。

## 运行边界

当前应用目标为 **Apple Silicon、macOS 27.2 及以上**。用 `CMAKE_OSX_DEPLOYMENT_TARGET=27.2` 构建 Foundation 和应用，在最终包核对 Info.plist、宿主、两个助手、Foundation、11 个模块和 6 个视图的实际部署版本。单个组件声明的更低版本不改变整包要求。本机采用临时签名，跨机分发仍需另行验证。

| 功能 | 运行位置 | 验收要点 |
|---|---|---|
| 正式宿主与插件 | `Contents/MacOS` 和 `Logic/{Module,View}` | 移动整个应用到含中文与空格的新路径，核实插件身份、Qt Cocoa、Foundation 及相对动态库引用 |
| 内核 | 正式包固定在 `Contents/Resources/codex-runtime`，平铺测试树在宿主同级 | 主仓记录的子模块、Cargo 逐项构建证据、Mach-O 架构、可执行文件摘要及编入宿主的清单摘要全部一致。包内缺失时不得回退到其他位置 |
| 模型中继和 REA | 随包 Python、Node 与 REA | 只用保存的模型和项目设置。离线验收使用回环服务，不读取或启动个人模型。检查随包解释器移动后能否加载标准库和原生扩展 |
| 普通命令与受管构建 | 原生 app-server 管理普通命令。受管路径由 `AgentIsolationHost` 启动一次性 Linux 客体 | 两种路径分别检查取消和后代回收。虚拟机不能访问宿主项目原件。探测失败时受管操作必须明确报错 |
| 本机数据 | 系统应用数据目录 | 核对目录实际身份、跨实例锁和退出顺序。当前 Mac 模型凭据文件限本账户读写，未接入系统钥匙串。不可把应用数据目录加入发布包或提交 |

[隔离入口](../AgentApp/Launcher/IsolationHost/main.cpp)只交付筛选过的工作副本和必要凭据。宿主先核实调用身份、目录与租约，收到放行后才允许执行。取消时关闭控制通道，核对虚拟机及其进程组退场。工单引用、当前成功见证和保留期内的产物受保护，无法证明可退役时保留原件。

### 需要单独复测的边界

- **启动参数**　正式应用单独收到 `--smoke-test` 或带值变体时须在初始化资料目录前拒绝。正式包的内核自检入口为 `--verify-codex-runtime`。离屏回放、夹具和故障注入由独立测试宿主承担。
- **资料目录**　用独立测试目录模拟内核或中继未退出、启动前崩溃及再次启动。检查原进程尚存时新宿主停止初始化，核实已退出后可以恢复。磁盘中的进程号不能直接用来终止进程。
- **工作副本**　自动输入、显式输入和整树输入都检查每个普通文件的 512 MiB 上限。自动选择还限制总量和条目数。用边界值及超限文件验证错误指向实际路径。另在有并行任务时强停隔离助手，确认只回收失去租约的交换副本。
- **网络检查**　在 Foundation 独立构建 `Tests/NetChecks`。确定性连接拒绝和真实未监听回环端口分开运行，后者可能等到客户端取消。两条路径都要核对唯一终态和资源归还，再看背压、重连及 UDP 后续检查。

## 构建顺序

使用 Xcode 命令行工具、CMake、Ninja、pkg-config、Qt 和项目锁定的 Rust 工具链。配置时给出工具的绝对路径。核对 [Mac 依赖清单](../AgentApp/CMake/MacDependencies.json)、[客体清单](../AgentApp/Tools/MacIsolation/guest.lock.json) 和 [内核部署说明](../AgentApp/Tools/Codex/README.md)。将受控输入放在忽略的 `build-tools` 下，保留来源和哈希。正式宿主不会在启动时安装缺少的依赖。

1. 先构建 Foundation Release SDK。可使用 `build-tools/foundation/build` 作为构建目录，`FOUNDATION_BIN_DIR` 指向 `build-tools/foundation/sdk` 的绝对路径，目标为 `arm64-osx`。启用 `FOUNDATION_BUILD_MAC_CHECKS`。首次准备依赖后关闭自动安装，复跑 `FoundationMacPlatform` 和 `FoundationMacDetachedProcess`。
2. 在 `AgentApp/build` 配置 Ninja，指定 `CMAKE_BUILD_TYPE=Release`、`CMAKE_OSX_ARCHITECTURES=arm64`、`CMAKE_PREFIX_PATH`、`FOUNDATION_BIN_DIR`、`Python3_EXECUTABLE`、`AGENTAPP_CODEX_GIT` 和 `CMAKE_MAKE_PROGRAM`。开启 `BUILD_TESTING` 和 `AGENTAPP_TEST_LINUX_ISOLATION`。构建 `AgentAppCodexRelease`，确认来源为干净的锁定源码和 Cargo release。
3. 在新的构建目录用同一提交和架构独立构建另一个 `AgentAppCodexRelease`。禁止复用第一个目录的目标缓存或运行包。比较两份清单中的源提交、构建项和文件摘要。若程序字节完全相同，同提交异包场景仍待验证。
4. 在 `AgentApp/cmake-build-mac-release` 中用相同目标关闭 `BUILD_TESTING`。将 `AGENTAPP_CODEX_RELEASE_PACKAGE` 指向第一份完整 `codex-runtime` 目录，构建 `AgentAppBundle`。部署工具负责复核、装配和生成宿主校验头。下次升级前清空该来源配置。
5. 回到测试树，指定 `AGENTAPP_TEST_MAC_BUNDLE` 为正式 `AgentApp.app` 的绝对路径，指定 `AGENTAPP_TEST_CODEX_ALTERNATE` 为第二份完整 `codex-runtime` 的绝对路径。重新配置并构建全部目标，核实测试计划中存在 `Agent.Tests.ReleaseRuntime`、`Agent.Tests.ReleaseHost`、`Agent.Tests.ReleaseBundle` 及真实隔离用例。

## 验收记录

跑内核的无项目目录用例时，把 Rust 测试夹具的临时目录放在任何 Git 工作区之外。测试会向上查找项目标记，放在主仓的构建目录下会发现主仓的 `.git`。仅为独立 Rust 测试设置临时目录。正式应用使用已保存的项目和模型设置。

沿用[并行离线验收](AgentApp当前架构.md#并行离线验收)的筛选、并行槽和资源锁。每次使用新目录保存计划、完整日志、JUnit、阶段输出和临时目录差异。不得同时在同一树中运行多份 CTest。核实计划与执行数相等、失败及跳过为零，并另查子测试的跳过原因。核查测试退出时的子进程、租约、日志目录、临时插件和调试文件。

平铺测试和应用包应分别运行虚拟机工作负载。检查两棵构建目录的 `Launcher/IsolationHost/Guest.h` 中 `VM_SUPERVISOR_SHA` 与当前 `Modules/ToolRunModule/isolated_exec.py` 的 SHA-256 相同。监督器发生变化后需重新装配客体和宿主。在主仓根目录对已生成的正式包执行下列检查。

```sh
app="$PWD/AgentApp/cmake-build-mac-release/bin/Release/AgentApp.app"
/usr/bin/codesign --verify --deep --strict "$app"
"$app/Contents/MacOS/AgentApp" --verify-codex-runtime
"$PWD/build-tools/macos/python/bin/python3.12" -B -u AgentApp/Tests/CheckTicketNamespace.py \
  --scratch "$PWD/AgentApp/build/Tests" --mac-host "$app/Contents/MacOS/AgentIsolationHost"
```

宿主必须接受原包，拒绝命令行路径替代、污染环境中的外部内核、缺包、残损程序及同提交异包。部署脚本能验证第二个完整包自洽，原宿主仍须拒绝它。恢复原包后要求宿主重新通过。确认最终应用不含测试驱动、模拟程序和 `AgentAppTestHost`。检查可执行文件、插件、全部随包组件的架构、签名和路径后，再按当次授权验证图形界面、中文输入、系统文件选取与退出重启。

向外分发前另核第三方许可、源代码提供义务、签名和公证。开发机临时签名只供本机功能验证。

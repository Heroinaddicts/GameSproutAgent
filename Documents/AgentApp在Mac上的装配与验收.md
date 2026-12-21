# AgentApp 在 Apple Silicon 上的装配与验收

本页描述 macOS 的构建和验收步骤。Windows Release 的验收记录只适用于 Windows。目标为 Apple Silicon 和 macOS 27.2 及以上，Intel、正式签名与公证需要单独验证。

## 输入与构建

从主仓根目录执行。核对主仓锁定的 Foundation 和 GameSproutCodex 提交，使用受控工具的绝对路径及 [Mac 依赖清单](../AgentApp/CMake/MacDependencies.md)。构建与验收脚本使用 Python。应用内的模型请求由内核直接发送。专业工具使用随包 Node 和 REA。

1. 用 arm64 工具链构建 Foundation Release SDK，启用 `FOUNDATION_BUILD_MAC_CHECKS` 并运行 `FoundationMacPlatform` 和 `FoundationMacDetachedProcess`。
2. 在 `AgentApp/build` 配置 Ninja，指定 `CMAKE_BUILD_TYPE=Release`、`CMAKE_OSX_ARCHITECTURES=arm64`、`CMAKE_OSX_DEPLOYMENT_TARGET=27.2`，显式指定 Qt、Foundation、Python、Git 和 Ninja 的路径。开启 `BUILD_TESTING`，按[内核部署说明](../AgentApp/Tools/Codex/README.md)构建 `AgentAppCodexRelease`，检查 Cargo 的 release 记录。
3. 在独立构建目录重新构建同一提交的内核，使用独立目标缓存。比较两份清单的来源与文件摘要。若字节完全相同，同提交换包仍需另验。
4. 在 `AgentApp/cmake-build-mac-release` 使用同一架构和部署目标，关闭 `BUILD_TESTING`。将 `AGENTAPP_CODEX_RELEASE_PACKAGE` 指向第一份完整运行包，指定 `AGENTAPP_MAC_NODE_ROOT` 与 `AGENTAPP_MAC_REA_ROOT`。构建 [AgentAppBundle](../AgentApp/CMake/MacBundle.cmake)。升级前清空先前的运行包来源配置。
5. 回到测试树，将 `AGENTAPP_TEST_MAC_BUNDLE` 指向正式 `AgentApp.app`，将 `AGENTAPP_TEST_CODEX_ALTERNATE` 指向第二份运行包。重新配置、构建所有测试目标，检查测试计划包含 `Agent.Tests.ReleaseRuntime`、`Agent.Tests.ReleaseHost` 与 `Agent.Tests.ReleaseBundle`。

## 验收

```sh
app="$PWD/AgentApp/cmake-build-mac-release/bin/Release/AgentApp.app"
/usr/bin/codesign --verify --deep --strict "$app"
"$app/Contents/MacOS/AgentApp" --verify-codex-runtime
```

- 分别核验平铺测试目录和正式包。正式包使用 `Contents/Resources/codex-runtime`。核对宿主、Foundation、四个模块、一个视图的身份与架构，检查 Qt Cocoa、相对动态库引用及移动到含中文和空格路径后的启动。测试宿主和测试驱动不得打入正式包。
- 正式宿主应拒绝缺包、残损程序和同提交异包。验证外部环境和命令行不能切换内核或打开测试入口。核对应用数据目录的身份、跨实例锁、凭据文件的账户访问权限与退出后的进程回收。
- 在隔离项目内使用本机回环服务完成[原生会话验证](AgentApp原生开发流程.md)，核对实际文件、审批、原生工具回执、断线恢复、子代理及只读 REA。另查 macOS 沙箱的实际权限。
- 用 CTest 执行全部离线测试。保存计划、JUnit 和完整日志，比对计划与实际运行项目，记录失败、跳过及未启用的条件项。检查临时插件、隔离资料目录和后台进程是否清理。

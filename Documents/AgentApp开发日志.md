# AgentApp 开发日志

## 2026-12-03 · Qt 宿主与插件工程首次入库

这次交付可以启动、加载插件并运行测试的 Windows ARM64 桌面宿主。正式构建随附一个 `HierarchyUI` 停靠面板，当前内容是空白 Qt 表单。项目管理、会话、Codex 接入、个人 SDD 和共享模型网关的交付范围及验收条件见[第一版架构设计](GameSproutAgent-第一版架构设计.md)。[AgentApp 开发原始提纲](AgentApp开发.txt)保留了讨论时的接口草案，开发时以[插件规范](AgentApp插件开发规范.md)和[公开头文件](../AgentApp/Launcher/AgentLauncherApi.h)为准。

### 工程与插件运行

| 改动 | 原因和结果 |
|---|---|
| 接入 Foundation SDK | 主仓记录 Foundation 子模块提交 `47eeb131`。AgentApp 的宿主和插件使用 Foundation 的公开接口及对应配置的本机库。客户端 CMake 可以独立配置，构建这条路径无需 GameSproutEditor、游戏 Runtime 或 Player。 |
| 建立 Qt 主窗口 | Launcher 创建 `QApplication` 和 `AgentMainWindow`，在 Foundation 启动、插件完成 `LaunchFinished` 后显示主窗口。关闭主窗口会退出事件循环，随后释放插件和 Foundation。零插件环境也能打开窗口，曾通过实际打开窗口、发送系统关闭消息并检查退出码验证。 |
| 接入原生停靠面板 | 参考 GameSproutEditor 中主窗体管理 Docker、业务 View 提交控件的分工。View 用稳定 ID 和初始停靠区域注册自己的控件，主窗体负责持有 Dock、处理浮动和登记“视图”菜单。点击关闭后可重新显示原面板；退出或启动失败时，View 先退订，再移除 Dock 并释放内容。 |
| 建立 Module 与 View 的调用契约 | Module 提供业务命令、快照和事件，View 将输入转换为命令并订阅结果。宿主先登记全部可用插件，再对每个阶段依次调用 Module 和 View，同类按名称排序。阶段回调在目标组件完成相应阶段后执行。失败时对已进入生命周期的组件逆序回滚，插件库保留到 Foundation 释放之后。 |
| 更新插件 ABI | 新增 View 停靠接口，把 Module 可用的公共查询接口与 View 的 UI 接口分开，插件 ABI 升至 `3`。宿主在请求插件实例前检查导出的版本号；以前编译的插件需要按新头文件重新构建。 |

### CMake、生成器与开发环境

| 改动或问题 | 处理与验证 |
|---|---|
| Visual Studio 出现额外工程 | 将运行库复制规则并入 `AgentApp` 构建。用测试 Module 的版本握手覆盖旧 ABI 的拒载场景，移除独立的旧版本测试工程。启用四项 CTest 并收起 `ALL_BUILD`、`RUN_TESTS`、`ZERO_CHECK`，解决方案不再生成四个 CDash 仪表盘工程。 |
| Debug 报 `LNK1104` | 初期只验了 Release。切到 Debug 后，宿主和两个测试插件都找不到 `FoundationUtils.lib`。为 Debug 单独构建整套 ARM64 SDK，放在 `Foundation/Bin/Debug`，Release 使用 `Foundation/Bin`。静态库、导入库、运行时 DLL 和 Qt 均按配置选择和部署。分别运行两种配置，覆盖实际跨 DLL 调用。 |
| 生成业务组件 | `CreateComponent.py` 按 Module 或 View 模板生成组件实现、导出入口、私有 `Header.h`、CMake 入口和同类 `Interface/` 下的公共头。View 另有 Designer 表单。名称检查覆盖已有组件、保留目标及 `Header.h` 的文件名冲突。正式 DLL 部署到宿主同级 `Logic/Module` 和 `Logic/View`。 |
| 区分解决方案分组与工程文件树 | 先用目标属性 `FOLDER` 将工程归入 `Module`、`View`。随后对照参考工程 `Console.vcxproj.filters`，确认根级实现文件、实现头、导出入口和 `Header.h` 都没有筛选器。模板和已有 `HierarchyUI` 通过公共 CMake 规则按实际相对目录设置 `source_group(TREE ...)`。View 的表单、样式、资源按所在目录显示，组件内的 CMake 构建树和 Qt 自动生成目录从源码收集范围排除。 |
| 支持独立构建 | 从真实模板生成临时 Module 和 View，同时检查主解决方案和各自的独立工程。首次配置后新增深层源码和表单，常规构建自动收集、编译；独立构建目录中的测试文件未进入目标。独立工程可浏览同类公共接口。 |
| 安装生成器所需的 Python | 本机为所有用户安装了 ARM64 Python 3.15.2，系统 PATH 可解析 `python`、`python3`、`pip`。已用仅含系统 PATH 的进程运行解释器和 pip，并检查普通用户的读取执行权限。此项是本机开发环境操作。 |

### 提交前复验

在 Visual Studio 2026、Qt 6.12.1、Windows ARM64 环境重新配置并构建同一个 AgentApp 解决方案。Debug、Release 各自运行以下四项测试，均为 **4/4 通过**。随后分别从两套正式部署目录运行 `AgentApp.exe --smoke-test`，均加载 **0 个 Module、1 个 View**，完成一次更新并正常释放 Foundation。

| 测试 | 实际检查 |
|---|---|
| `Agent.FoundationLifecycle` | 从默认部署目录启动，完成 Foundation 与插件的一轮更新后退出。 |
| `Agent.Plugins.Lifecycle` | 在隔离目录加载测试 Module 和 View，检查阶段调用与回调顺序；实际点击 Qt 按钮，经 Module 更新计数后刷新 View。检查 Dock 的登记、浮动、重新停靠、关闭及从菜单入口重开。 |
| `Agent.Plugins.Rollback` | 让测试 View 在已挂载面板、已订阅事件后报告启动失败，检查 View 退订和面板销毁，以及随后 Module 的释放顺序。 |
| `Agent.Plugins.ApiMismatch` | 测试插件报告不兼容版本，检查宿主在调用实例入口之前拒绝加载并报告对应插件。 |

另外从 Git 暂存快照导出整份 `AgentApp/` 到空目录，复用本机已构建的 Foundation SDK 和 Qt，重新生成 ARM64 Debug 工程。独立构建成功，四项测试全部通过，部署目录冒烟测试再次加载了 `HierarchyUI`。

提交清单包含 47 份文本文件及 1 个 Foundation 子模块指针。逐项检查了暂存对象的文件类型、大小和文档相对链接，并用 `git check-ignore` 验证模型权重、专家包、Strata 运行目录、Foundation SDK 二进制、主工程和独立组件的构建目录均受忽略规则保护。Qwen 历次服务配置、常驻策略和实测速率另见[部署日志](../deps/部署日志.md)。

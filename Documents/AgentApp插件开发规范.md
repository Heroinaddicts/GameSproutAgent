# AgentApp 插件开发规范

AgentApp 是 Qt Widgets 桌面程序。GameSproutEditor 的 `IDEWindow` 提供停靠容器，业务 View 提交内容控件，`DockerLayoutManager` 在各面板就绪后编排编辑器的默认布局。AgentApp 沿用这套职责分工，由 Launcher 创建 `QApplication` 和主窗体，启动 Foundation，装载插件并驱动生命周期。`AgentMainWindow` 通过 Qt 原生停靠容器管理区域、浮动、标签和“视图”菜单。每个 View 实现自己的子界面，Module 持有业务状态并执行命令。跨插件交互使用公开接口、回调和事件。[主窗体实现](../AgentApp/Launcher/AgentMainWindow.cpp) · [插件接口](../AgentApp/Launcher/AgentLauncherApi.h)

## 创建、编译与装载

从仓库根目录运行 Python 3 生成器。无参数时可交互选择类型和名称。

```powershell
$python = 'C:\Program Files\Python315\python.exe'
& $python -I -B AgentApp/CreateComponent.py Module Session
& $python -I -B AgentApp/CreateComponent.py View SessionPanel
```

| 类别 | 实现 | 供其他插件引用的接口 | 部署位置 |
|---|---|---|---|
| Module | `AgentApp/Modules/Session/` | `AgentApp/Modules/Interface/ISession.h` | `<exe目录>/Logic/Module/Session.dll`（Windows） |
| View | `AgentApp/Views/SessionPanel/` | `AgentApp/Views/Interface/ISessionPanel.h` | `<exe目录>/Logic/View/SessionPanel.dll`（Windows） |

生成的 CMakeLists 引入 [Launcher.cmake](../AgentApp/Launcher/Launcher.cmake)，按类型调用 `agent_add_plugin`。SDK 提供 `AgentApp::LauncherApi` 和公共头目录。Module 与 View 的目标名在整个工程内唯一，宿主也用这个名称查找组件。

Visual Studio 的解决方案文件夹使用单数 `Module` 和 `View`，对应磁盘上的 `Modules/` 和 `Views/`。以下展示上面生成的两个组件在解决方案中的手写文件。

```text
Module/Session                  View/SessionPanel
├─ CMakeLists.txt               ├─ CMakeLists.txt
├─ Session.cpp                  ├─ SessionPanel.cpp
├─ Session.h                    ├─ SessionPanel.h
├─ ExportModule.cpp             ├─ ExportView.cpp
├─ Header.h                     ├─ Header.h
└─ Interface/ISession.h         ├─ SessionPanel.ui
                                └─ Interface/ISessionPanel.h
```

`Header.h` 是组件私有的依赖入口，跨组件引用公共头 `I<名称>.h`。CMake 按磁盘目录生成 Visual Studio 文件筛选器，组件根目录中的文件直接出现在工程节点下。新增 C++ 源码、头文件和 View 的 `.ui`、`.qrc`、`.qss`、`Assets/` 资源在下一次构建时自动纳入工程。诸如 `Panels/` 的子目录会保留原有层级。主工程显示本组件的公共接口，独立配置组件时可浏览同类组件的公共头。Qt 生成文件及 CMake 规则由生成器管理。[组件 CMake 实现](../AgentApp/CMake/AgentPlugins.cmake)

先按[Windows 准备说明](../README.md)选定可信来源和目标架构。以下命令复用该页离线示例中的 `$offline` 参数表，准备同一解决方案的 Release 和 Debug SDK。Foundation 与 AgentApp 共用选定的 VS、Windows SDK 和目标架构。默认 Release SDK 位于 `AgentApp/build/_foundation/sdk`，Debug SDK 位于其 `Debug` 子目录。两个配置下的 `FoundationUtils.lib` 分别在对应 SDK 的 `Utils/release` 和 `Utils/debug` 中。

```powershell
.\Setup.ps1 -Mode Prepare -WithDebugSDK @offline
if ($LASTEXITCODE) { throw '准备依赖失败' }
$cmake = 'C:\Program Files\CMake\bin\cmake.exe'
$ctest = Join-Path (Split-Path -Parent $cmake) 'ctest.exe'
$build = (Resolve-Path -LiteralPath 'AgentApp/build').Path
& $cmake --build $build --config Release --parallel
if ($LASTEXITCODE) { throw 'Release 构建失败' }
& $ctest --test-dir $build -C Release --no-tests=error --output-on-failure -R '^Agent[.]FoundationLifecycle$'
if ($LASTEXITCODE) { throw '宿主生命周期验证失败' }
```

这里的 CTest 项以离屏模式启动独立的 `AgentAppTestHost --smoke-test`，使用隔离数据目录。正式 `AgentApp` 不接受测试开关，发布包也不包含测试宿主。生命周期检查只是专项测试，发布仍需完整 Release 验收。

单独配置组件时，以其目录作为 `cmake -S` 的源目录。可将 `-DAGENTAPP_BIN_DIR=<目标 exe 的实际目录>` 指到已有的同配置宿主，产物会写入相应的 `Logic` 子目录。调试与发布组件分别部署，避免不同运行库和 C++ ABI 混用。

## 接口与组件职责

- **Module 提供数据和客户端操作。** ProjectModule 读取原生项目名册、同步模型配置并保存界面选择，SessionModule 将内核状态整理成只读快照。View 依据快照启用操作，回合结果和审批权限由 Codex 决定。
- **View 负责子界面。** 在 `Initialize` 中创建 `QWidget`，用 Qt Designer 生成的 `setupUi` 建立子控件，再调用 `api->AddDock("SessionPanel", panel, AgentDockArea::Right)` 注册停靠面板。每个面板使用唯一、稳定的 ID。注册成功后宿主持有内容控件，View 保存借用的 `QDockWidget*`。若返回空指针，内容控件仍由 View 清理。View 将输入转换成 Module 的公开命令，通过事件和初始快照刷新控件。
- **停靠面板的显隐和释放。** 主窗体接收无父对象的内容控件，按唯一 UTF-8 ID 注册。标题取控件的 `windowTitle()`，为空时使用 ID。`Show()` 对停靠窗口调用 `show()` 和 `raise()`，`Hide()` 调用 `hide()`。用户关闭面板后可从“视图”菜单重新打开。关闭主窗体会退出应用。View 在 `Release` 里先退订，再调用 `api->RemoveDock(dock)`，由宿主同步销毁停靠窗口及其内容。启动中途失败也遵循同样的释放顺序。
- View 与 Module、View 与 View、Module 与 Module 均通过接口协作。调用方包含 `I<名称>.h`，通过 `AgentGetModule(api, session, Session)` 或 `AgentGetView(...)` 取得借用指针；必需依赖须检查查找结果。调用方不释放插件单例。按功能需要设计订阅和退订接口，明确谁持有状态、在哪个线程发事件、回调参数可保留多久。
- **一项职责有一个清楚的归属。** 避免在一个 Module 中同时实现会话管理、窗口布局和模型请求。单个源码文件不超过 **1000 行**。一个函数完成一个能命名的操作；当函数交织输入处理、状态变更、通知和错误恢复时按职责拆开。

## 注册与生命周期

每个 DLL 在一个实现文件中使用 `AgentModuleInstance(Type)` 或 `AgentViewInstance(Type)`。宿主依次检查 `GetAgentPluginApiVersion` 和 `GetAgentPluginAbi`，两者均匹配后才调用 `GetAgentModule` 或 `GetAgentView`。当前插件 API 版本为 **35**。IProjectModule 提供项目导航，ISessionModule 提供原生会话的快照和用户操作，ICodexAdapterModule 传输 RPC，IToolRunModule 提供 REA 专业扩展。中央页使用 `SetCentralPage` 注册、`RemoveCentralPage` 释放，宿主只接受一个中央页。注册失败时控件仍由 View 持有。C 导出入口取得插件单例，后续虚函数接口会跨 DLL 传递 C++ 对象。宿主、插件、Foundation 及 View 使用的 Qt 应匹配架构、构建配置和兼容的 C++ 运行库。改动虚接口布局或跨库签名时同步升级 ABI，重新编译宿主、插件并运行版本拒载测试。Module 通过 `AgentModuleApi` 取得 Foundation 和组件注册表，View 通过 `AgentViewApi` 查找组件和挂载面板。[插件装载器](../AgentApp/Launcher/PluginHost.cpp)

版本 35 的接口要求如下。

| 接口 | 调用约定 |
|---|---|
| [ISessionModule](../AgentApp/Modules/Interface/ISessionModule.h) | 对待发项执行 `StartQueued`、`RemoveQueued`、`SteerQueued` 时传入用户操作时看到的线程、条目 ID 和 `entryFingerprint`，转引导还要带当前回合 ID。通过 `NativeAction` 编辑或重排时传入 `queueFingerprint`。列表变化后刷新再确认，结果不确定的输入不得自动重发。 |
| [ICodexAdapterModule](../AgentApp/Modules/Interface/ICodexAdapterModule.h) | 在主线程处理异步 RPC。回调错误非空即表示失败。`thread/readState/update` 发生修订冲突时，可用返回的 `reason` 和 `readState` 更新显示，仍需用户重新确认。新建、分支和显式切换命名权限时用 `permissions` 选择原生 ID。恢复时该 ID 只用于核对，适配器移除权限和审批覆盖字段，按内核回报的实际配置、沙箱、审批策略与审核人核实。 |
| [IModelSettings](../AgentApp/Modules/Interface/IModelSettings.h) | `SaveModelSettings` 返回是否受理。同步拒绝时读取 `error`，不会再收到完成回调。受理后等回调确认原生读回和本地保存结果，再关闭编辑界面。 |
| [IToolRunModule](../AgentApp/Modules/Interface/IToolRunModule.h) | `ResolveReaRuntime` 接收已核实的项目绝对目录，在后台核验配套运行包并在主线程交回 Node 与包路径。未通过时两项为空。项目切换、断线及卸载后不得沿用迟到的结果。 |

[构建入口](../AgentApp/Launcher/Launcher.cmake) 自动汇总启动器 API、Module 和 View 公共接口头文件的相对路径及内容，结合编译器、指针宽度、Qt 版本生成指纹，并区分 Debug 和 Release。换行符差异不会改变指纹，修改注释也可能要求配套重编。独立构建插件时应使用同一套公共头文件与工具链。版本或指纹不符时，查看诊断中的插件路径，重新构建部署宿主和插件。

| 时点 | 组件要做的事 |
|---|---|
| 宿主启动 | Foundation 已初始化并启动，两个目录中的插件全部登记完毕，才进入生命周期。默认扫描位置由 exe 所在目录决定。 |
| `BeforeInitialize` | 查询依赖，登记目标组件的阶段回调。所有插件的接口都已可查，此时对方可能尚未初始化。 |
| `Initialize` | 创建自己的资源或控件。每个组件成功后，立即执行在该组件上登记的 initialized 回调。 |
| `Launch` | 连接依赖、注册扩展和监听，先订阅，再取一次初始状态。成功后执行该组件的 launched 回调。 |
| `LaunchFinished` | 所有 Launch 都成功后再建立需要完整数据的首次视图。所有插件完成此阶段后，Launcher 显示主窗口。 |
| `Update` | 由 Qt 主线程先驱动一次 Foundation，再驱动 Module 和 View。UI 依据事件更新，避免每帧跨模块扫描。 |
| `Release` | 先退订、停止异步生产者，再清理自有资源。倒序释放 View、Module 后由 Launcher 释放 Foundation，结束时才卸载 DLL。 |

启动和更新阶段先分发给 Module 再分发给 View，同类按插件文件名排序。释放按进入顺序逆序执行。表达依赖请使用阶段回调或 `LaunchFinished`。例如 Module A 依赖 View B 的初始化结果，可在 B 上注册回调，回调收到的是 **B 的 `AgentViewApi*`**。阶段回调只触发一次，返回 false 将终止启动。失败回滚覆盖已进入 `BeforeInitialize` 的组件，`Release` 需要能清理部分初始化的状态。组件释放后应已结束所有向它投递事件的订阅。

## 验收

1. 用生成器创建 Module 与 View，验证独立构建、聚合构建、DLL 导出和部署位置；从不同工作目录启动宿主也应能加载它们。
2. 用一对测试插件验证双向接口查询。点击面板上的 Qt 按钮后，View 发出命令，Module 更新数据并发出事件，View 刷新展示。检查停靠窗口的内容控件、所属主窗口和初始停靠区，验证关闭再打开面板后内容仍然可见，隐藏面板后主窗口仍然可见。
3. 在 View 启动中途制造失败，验证先退订 View，再清理 Module；用版本不符的 DLL 验证在取得插件实例前拒绝装载。
4. 运行测试并记录实际验证的平台、配置和覆盖范围。测试插件使用独立部署根，产品目录只容纳准备发布的组件。

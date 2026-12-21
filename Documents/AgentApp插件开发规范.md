# AgentApp 插件开发规范

AgentApp 是 Qt Widgets 桌面程序。GameSproutEditor 的 `IDEWindow` 提供停靠容器，业务 View 提交内容控件，`DockerLayoutManager` 在各面板就绪后编排编辑器的默认布局。AgentApp 沿用这套职责分工，由 Launcher 创建 `QApplication` 和主窗体，启动 Foundation，装载插件并驱动生命周期。`AgentMainWindow` 通过 Qt 原生停靠容器管理区域、浮动、标签和“视图”菜单。每个 View 实现自己的子界面，Module 持有业务状态并执行命令。跨插件交互使用公开接口、回调和事件。[主窗体实现](../AgentApp/Launcher/AgentMainWindow.cpp) · [插件接口](../AgentApp/Launcher/AgentLauncherApi.h)

## 创建、编译与装载

从仓库根目录运行 Python 3 生成器。无参数时可交互选择类型和名称。

```powershell
python AgentApp/CreateComponent.py Module Session
python AgentApp/CreateComponent.py View SessionPanel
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

下面的 PowerShell 命令使用已验证的 Windows ARM64、Visual Studio 2026 和 Qt 6 Widgets 工具链。安装 C++ ARM64 构建工具、Windows SDK 和支持该生成器的 CMake。首次构建先初始化 Foundation 子模块。Release SDK 存放在 `Foundation/Bin`，Debug SDK 存放在 `Foundation/Bin/Debug`，对应的 `FoundationUtils.lib` 分别位于各自 SDK 的 `Utils/release` 和 `Utils/debug` 子目录。两个配置共用 vcpkg 依赖目录。

```powershell
git submodule update --init -- Foundation
$sdkRoot = Join-Path $PWD 'Foundation/Bin'
$depsDir = Join-Path $PWD 'build-tools/agent-foundation/deps'
cmake -S Foundation -B build-tools/agent-foundation/obj-release -G "Visual Studio 18 2026" -A ARM64 "-DFOUNDATION_BIN_DIR:PATH=$sdkRoot" "-DFOUNDATION_DEPS_DIR:PATH=$depsDir"
cmake --build build-tools/agent-foundation/obj-release --config Release --target Foundation --parallel
cmake -S Foundation -B build-tools/agent-foundation/obj-debug -G "Visual Studio 18 2026" -A ARM64 "-DFOUNDATION_BIN_DIR:PATH=$sdkRoot/Debug" "-DFOUNDATION_DEPS_DIR:PATH=$depsDir"
cmake --build build-tools/agent-foundation/obj-debug --config Debug --target Foundation --parallel
```

生成一次 AgentApp 解决方案后，可以在 Visual Studio 中切换配置。先将 `$qtPrefix` 改为本机包含 `lib/cmake/Qt6/Qt6Config.cmake` 的 ARM64 Qt 安装目录。以下命令验证 Debug，将 `Debug` 换成 `Release` 即可验证发布构建。复用其他位置的 SDK 时，用 `FOUNDATION_BIN_DIR` 指定基础 SDK 目录，用 `AGENTAPP_FOUNDATION_DEBUG_BIN_DIR` 指定独立 Debug SDK。两个参数适用于宿主和独立插件。

```powershell
$qtPrefix = 'C:/Qt/6.12.1/msvc2022_arm64'
cmake -S AgentApp -B AgentApp/build/arm64 -G "Visual Studio 18 2026" -A ARM64 "-DCMAKE_PREFIX_PATH:PATH=$qtPrefix"
cmake --build AgentApp/build/arm64 --config Debug --parallel
ctest --test-dir AgentApp/build/arm64 -C Debug --output-on-failure
.\AgentApp\build\arm64\bin\Debug\AgentApp.exe --smoke-test
```

单独配置组件时，以其目录作为 `cmake -S` 的源目录。可将 `-DAGENTAPP_BIN_DIR=<目标 exe 的实际目录>` 指到已有的同配置宿主，产物会写入相应的 `Logic` 子目录。调试与发布组件分别部署，避免不同运行库和 C++ ABI 混用。

## 接口与组件职责

- **Module 提供数据和客户端操作。** ProjectModule 读取原生项目名册、同步模型配置并保存界面选择，SessionModule 将内核状态整理成只读快照。View 依据快照启用操作，回合结果和审批权限由 Codex 决定。
- **View 负责子界面。** 在 `Initialize` 中创建 `QWidget`，用 Qt Designer 生成的 `setupUi` 建立子控件，再调用 `api->AddDock("SessionPanel", panel, AgentDockArea::Right)` 注册停靠面板。每个面板使用唯一、稳定的 ID。注册成功后宿主持有内容控件，View 保存借用的 `QDockWidget*`。若返回空指针，内容控件仍由 View 清理。View 将输入转换成 Module 的公开命令，通过事件和初始快照刷新控件。
- **停靠面板的显隐和释放。** 主窗体接收无父对象的内容控件，按唯一 UTF-8 ID 注册。标题取控件的 `windowTitle()`，为空时使用 ID。`Show()` 对停靠窗口调用 `show()` 和 `raise()`，`Hide()` 调用 `hide()`。用户关闭面板后可从“视图”菜单重新打开。关闭主窗体会退出应用。View 在 `Release` 里先退订，再调用 `api->RemoveDock(dock)`，由宿主同步销毁停靠窗口及其内容。启动中途失败也遵循同样的释放顺序。
- View 与 Module、View 与 View、Module 与 Module 均通过接口协作。调用方包含 `I<名称>.h`，通过 `AgentGetModule(api, session, Session)` 或 `AgentGetView(...)` 取得借用指针；必需依赖须检查查找结果。调用方不释放插件单例。按功能需要设计订阅和退订接口，明确谁持有状态、在哪个线程发事件、回调参数可保留多久。
- **一项职责有一个清楚的归属。** 避免在一个 Module 中同时实现会话管理、窗口布局和模型请求。单个源码文件不超过 **1000 行**。一个函数完成一个能命名的操作；当函数交织输入处理、状态变更、通知和错误恢复时按职责拆开。

## 注册与生命周期

每个 DLL 在一个实现文件中使用 `AgentModuleInstance(Type)` 或 `AgentViewInstance(Type)`。宿主依次检查 `GetAgentPluginApiVersion` 和 `GetAgentPluginAbi`，两者均匹配后才调用 `GetAgentModule` 或 `GetAgentView`。当前插件 API 版本为 **30**。IProjectModule 提供项目导航，ISessionModule 提供原生会话的快照和用户操作，ICodexAdapterModule 传输 RPC，IToolRunModule 提供 REA 专业扩展。中央页使用 `SetCentralPage` 注册、`RemoveCentralPage` 释放，宿主只接受一个中央页。注册失败时控件仍由 View 持有。C 导出入口取得插件单例，后续虚函数接口会跨 DLL 传递 C++ 对象。宿主、插件、Foundation 及 View 使用的 Qt 应匹配架构、构建配置和兼容的 C++ 运行库。改动虚接口布局或跨库签名时同步升级 ABI，重新编译宿主、插件并运行版本拒载测试。Module 通过 `AgentModuleApi` 取得 Foundation 和组件注册表，View 通过 `AgentViewApi` 查找组件和挂载面板。[插件装载器](../AgentApp/Launcher/PluginHost.cpp)

版本 30 将运行中输入改为带技能的排队请求，通过队列项 ID 引导当前回合，并在引导未确认时向工作台返回可取回的输入。[构建入口](../AgentApp/Launcher/Launcher.cmake) 自动汇总启动器 API、Module 和 View 公共接口头文件的相对路径及内容，结合编译器、指针宽度、Qt 版本生成指纹，并区分 Debug 和 Release。换行符差异不会改变指纹，修改注释也可能要求配套重编。独立构建插件时应使用同一套公共头文件与工具链。版本或指纹不符时，查看诊断中的插件路径，重新构建部署宿主和插件。

版本 25 在 `CollaborationRequest` 增加任务状态和已同步规格版本。`ICollaborationModule::Create` 根据原始需求和分工内容自动匹配规则，`AdvanceWorkflow` 推进经身份与修订核对的步骤。直接处理用户请求时使用 `ISessionWorkflow`，界面通过 `SessionProgress` 读取摘要。通知编号为 0 表示会话任务状态更新，不触发派单与工单列表刷新。`IWorkflowJournal` 只由宿主记录真实工具结果，不能向模型开放自填构建回执的入口。具体约束见[原生开发流程](AgentApp原生开发流程.md)。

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

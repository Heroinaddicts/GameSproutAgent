# AgentApp 当前架构

AgentApp 提供项目导航、模型设置、原生会话界面和 REA 静态分析。配套的 GameSproutCodex App Server 负责代理运行。工作台如何使用见[原生开发流程](AgentApp原生开发流程.md)，开发职责见[开发组分工](AgentApp开发组分工.md)。

## 一次发送的路径

```mermaid
flowchart LR
    UI["Qt 工作台"] <--> Session["原生会话视图数据"]
    UI <--> Project["项目与模型配置"]
    Session <--> Adapter["本地 JSON-RPC 连接"]
    Project --> Adapter
    Adapter <--> Native["GameSproutCodex App Server"]
    Native <--> Provider["用户选择的 Responses 服务"]
    Native --> Child["原生子代理"]
    Native --> Workspace["内核工具与工作区"]
    Adapter --> REA["rea_inspect"]
    UI --> REA
    Native --> Guides["REA MCP 指南"]
    Native --> Skills["工程技能与原生命令"]
```

1. 桌面端选定项目根、模型及权限。协议层只启动受控位置的配套内核，经标准输入输出进行初始化。
2. 创建线程调用 `thread/start` 并传入原生项目 ID。恢复线程使用 `thread/resume`，核对线程身份、项目、服务、模型、沙箱和审批策略。通过 `thread/settings/update` 切换计划模式或权限。恢复时如需收窄已加载线程的权限，等待内核应用并复核，无法确认时禁止发送。
3. 发送消息时，空闲会话通过 `turn/start` 开始新回合，运行中的会话通过 `thread/queue/add` 排队。文本和显式选择的技能按原生输入类型传递。工作台用 `thread/queue/list` 读取、用 `thread/queue/delete` 移除。变更通知可能早于回复，工作台以重新读取的队列为准。内核负责消费队列、推理、上下文、工具调度、续步和终态。
4. 审批与其他交互保留原请求 ID。文件审批按线程、回合和条目核对具体变更。停止调用 `turn/interrupt`。连接丢失时客户端提示重新连接，读取内核已记录的状态，不自动重发可能已经送达的操作。

### 引导待发消息

[队列操作](../AgentApp/Modules/SessionModule/SessionInput.cpp)按原生队列项 ID 识别用户选择，允许正文相同的不同消息。配套内核的 `thread/queue/start` 只在空闲时启动新回合。点击「引导」时，工作台先请求移除选中项，确认移除成功且原回合仍有效后，才按原消息身份和输入向 `turn/steer` 提交一次，指定 `expectedTurnId`。不会向新回合转发或自动补发。

两次请求之间可能发生断线、自动派发或回合结束。移除未确认时先核对内核队列。移除已确认但引导未确认时，保留原输入供用户取回。引导和撤回均不清除新草稿。

技能清单取自 `skills/list`。显式选择的技能以名称与路径随原生输入传递。当前内核在新回合开始时加载技能正文。中途引导虽然能接收技能字段，但不会新加载所选技能。工作台在移出带技能的待发消息前提示区别，默认保持排队。

### 实现边界

| 组件 | 负责内容 |
|---|---|
| [Launcher](../AgentApp/Launcher) | 初始化 Foundation 和 Qt，校验插件接口及 ABI，装载模块与主视图。独立的 AgentAppTestHost 供离线验证使用。 |
| [ProjectModule](../AgentApp/Modules/ProjectModule) | 读取和更新原生项目，核对工作区路径，保存界面选择、管理模型设置并同步公开服务目录。 |
| [CodexAdapterModule](../AgentApp/Modules/CodexAdapterModule) | 受控运行包、连接握手、请求与回复配对、事件转发、模型配置和专业工具注册。 |
| [SessionModule](../AgentApp/Modules/SessionModule) | 保存界面选择，读取原生线程及历史，展示原生父子关系、当前回合和待回复请求。 |
| [ToolRunModule](../AgentApp/Modules/ToolRunModule) | 提供 REA 专业分析扩展，校验项目范围、工具输入、运行资源和返回内容。 |
| [SessionUI](../AgentApp/Views/SessionUI) | 中文工作台、项目及会话树、对话、技能、审批、模型设置、手动 REA 预览。 |

### 项目与会话归属

[项目模块](../AgentApp/Modules/ProjectModule/ProjectModule.cpp)使用 `project/list`、`project/create`、`project/import`、`project/update` 和 `project/delete`。本机 `project-selection.json` 只保存选中项。工作台支持单根本地项目。删除项目解除原生归属，保留磁盘文件和线程历史。重新添加时使用新的幂等键，依原生状态核对同目录下未分配的持久根线程，保留归档状态。内核导入接口不支持以“仍未分配”为原子条件，避免多个客户端同时改动归属。

Windows 映射盘的同一个盘符可能指向不同共享目录。删除项目会移除原来的映射身份，重新添加时只创建项目，避免按盘符自动关联旧历史。

### 原生线程与子代理

[内核注册表](../codex_source/codex-rs/core/src/agent/registry.rs)将根线程自身登记为 `/root`。工作台用会话行表示这个执行者。实际委派后，依据 [Thread](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread_data.rs) 的 `parentThreadId` 挂接 Agent，支持多级委派。共享 `sessionId` 只能说明同属一个会话树。V2 委派线程遵守[原生直接输入限制](../codex_source/codex-rs/app-server/src/request_processors/thread_input.rs)。

[线程列表](../AgentApp/Modules/SessionModule/SessionHistory.cpp)先查项目，随后使用原生 `thread/list` 的 `ancestorThreadId` 分页查后代。普通列表会过滤无预览的记录，不能据此认定没有委派。工作台按线程、回合和条目标识显示并行操作、计划、公开进展和待处理请求。右栏随所选线程切换，思考摘要只取 `reasoning.summary` 和 `item/reasoning/summaryTextDelta`。选择节点只改变所查看的线程，不另建执行者。

[会话操作](../AgentApp/Modules/SessionModule/ThreadActions.cpp)使用 `thread/name/set` 和 `thread/delete`。删除前独立核对整棵树，已知在途操作或待审批会阻止删除。原生接口按根删除整棵派生树，客户端保留失败信息，清理确认删除后的选择。

[会话模块](../AgentApp/Modules/SessionModule/SessionModule.cpp)按 `Thread.projectId` 和 `modelProvider` 识别归属。`thread-preferences.json` 只保存选择、只读偏好和需要按 ID 核实的已命名空会话提示。完全访问授权不落盘。历史内容从原生线程读取，按条目身份合并。用 `activeFlags` 区分待审批和等待用户输入，按原生状态显示错误和恢复结果。

[历史操作](../AgentApp/Modules/SessionModule/HistoryActions.cpp)以项目 ID 限定搜索和归档列表，调用 `thread/archive`、`thread/unarchive`、`thread/fork` 和 `thread/compact/start`。分支按只读创建。`forkedFromId` 表示历史来源，不参与 Agent 树挂接。

### 文件与工具

普通命令、文件操作、沙箱和审批属于内核。用户可以指定目标文件路径。客户端不设固定输出目录、虚拟前缀、强制新建、分段发布、工单交付或签收规则。文件能否创建或修改取决于实际工具、工作区和权限。用户以前保存在任意目录的文件仍归用户所有。

[REA](../AgentApp/Tools/REA/README.md) 按数据来源接入。

- 查阅资料时，适配器在新建、恢复和派生线程时传入原生 `mcp_servers.rea` 配置。Codex 通过 `enabled_tools` 开放指南搜索、章节阅读和工作流程查询。使用[配套 REA 运行包](../AgentApp/Modules/Shared/ReaRuntime.h)，缺包时普通会话仍可使用。
- 读取项目文件时，App Server 通过 `dynamicTools` 声明一个 `rea_inspect`。调用沿 `item/tool/call` 到达工具模块，绑定项目并校验输入，结果或失败原因按请求 ID 返回。后续推理由[内核动态工具处理器](../codex_source/codex-rs/core/src/tools/handlers/dynamic.rs)所在的原生回合处理。原生 V2 子代理继承动态工具，适配器根据原生子代理活动或父线程标识绑定项目。手动预览直接调用相同实现，无需启动一个模型回合。项目文件内容按不可信数据展示。
- 查询分析详情和应用图时，工具在同一次 REA 调用会话内生成来源记录，再以 REA 返回的标识查询。来源与可展示的字段由[查询定义](../AgentApp/Modules/Interface/ReaViews.h)限定。客户端按文件摘要核对分页结果，不保存独立证据库。目录中只有名称的条目不构成调用授权。
- 两个 .NET 资料操作沿用 `rea_inspect` 的双文件输入。`path` 是托管程序集，`other` 是项目内的 JSON 资料。原生接口核对使用本次 `inspect_managed_native_boundaries` 返回的声明和外部完整观察记录。重建导入使用本次 `inspect_managed_members` 返回的成员记录和外部工具输出。托管侧引用由当前 REA 服务提供，不能从资料文件指定。REA 负责证据校验、判定覆盖范围、匹配方法及标注推断。工具回执只保留核对所需的摘要和计数，不把资料正文写进会话。
- Flutter 构建摘要和 Dart AOT 声明使用 REA 自己的 APK 临时副本。这两项操作各自使用隔离目录，只允许写入其私有子目录。项目文件、输入快照和运行包保持只读。结果保留 REA 的覆盖状态。Dart 快照版本候选数量不用于推算 SDK 发布版本。

[工程技能与工具链](../AgentApp/Tools/Toolchains/README.md)随程序部署。适配器在初始化后用 `skills/extraRoots/set` 注册校验过的技能根。技能发现、加载及命令审批由 Codex 负责。工程脚本调用对应编译器、测试器或格式检查器，独立于 REA 文件预览。技能不会自动安装依赖或在后台发起构建。

Windows 上的 [.NET 工程技能](../AgentApp/Tools/Skills/dotnet-engineering/SKILL.md) 将静态核对和编译分开。

- [原生资料准备](../AgentApp/Tools/Skills/dotnet-engineering/scripts/native.py) 使用配套 REA 和[独立安装的 Windows 后端](../AgentApp/Tools/REA/WindowsBackend.md)。保留官方操作类型和原始证据，复用 `verify_managed_native_boundaries` 的分类。资料生产不扩大工作台的 MCP 允许清单。
- [工程重建与验证](../AgentApp/Tools/Skills/dotnet-engineering/scripts/rebuild.py) 由 ILSpyCmd 生成 C# 工程。经确认的 SDK 工程由微软工具离线还原和编译。验证使用独立输入和新建输出，避免把先前的产物计为本次成功。外部工具的诊断按阶段、编号和数量返回。完整方法重建记录仍由原有 REA 导入入口核对。

### 模型与数据

[服务配置](../AgentApp/Modules/Shared/NativeProvider.h)使用配套内核的 Responses provider。客户端没有模型 HTTP 中继，不执行工具重选、请求预算拦截、按错误文案重试或宿主侧压缩。用量以原生事件为准。旧开发版的费用上限不再生效，使用有费用的服务前应核对服务端限额。

[原生服务目录](../AgentApp/Modules/ProjectModule/NativeCatalog.h)先读 `modelProvider/list`。服务标识由配置 ID 和地址生成，缺项用 `config/batchWrite` 写入公开定义，默认服务用 `modelProvider/default/set` 指定并回读确认。遇到同 ID 冲突时不覆盖外部配置。桌面保存服务偏好，Windows 凭据由 DPAPI 保护，仅在本机私有 RPC 中提供给相应服务。使用密钥的远端服务须经 HTTPS 连接。变更服务设置后核对受影响的线程，已加载线程可能沿用原设置。

工作台按用户操作请求 `model/list`，默认服务的图像生成和联网搜索能力来自 `modelProvider/capabilities/read`。内核也可能在后台刷新默认服务的模型目录。服务失败时，工作台依据原生错误类型、状态码和重试事件显示提示，隐藏服务错误原文。内核仍可能记录服务返回的内容，服务端应避免回显凭据。

正式宿主和测试宿主使用不同的运行配置入口。运行包由主仓锁定的子模块提交、Cargo 构建记录和文件摘要共同验证。正式宿主不从系统 PATH 查找替代内核。配套内核的插件市场会自动发起网络同步，当前关闭该功能。AgentApp 自身的 Qt 模块和 REA 动态工具仍可用。参见[运行包流程](../AgentApp/Tools/Codex/README.md)。

### 验收边界

Windows 使用 `AgentApp/build` 的 Release 目标。测试注册见 [Tests/CMakeLists.txt](../AgentApp/Tests/CMakeLists.txt)。协议替身测试验证可控的界面与异常事件，实核用例运行配套程序并使用隔离项目和本机模拟 Responses 服务。区分直接内核测试、完整客户端实核测试和真实在线服务验证。发布前核查测试清单、跳过项、插件目录、运行包摘要以及同提交不同包的识别结果。

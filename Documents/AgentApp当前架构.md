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
```

1. 桌面端选定项目根、模型及权限。协议层只启动受控位置的配套内核，经标准输入输出进行初始化。
2. 创建线程调用 `thread/start`。恢复线程使用 `thread/resume`，校验返回的线程身份、模型、沙箱类型和审批策略。模型和服务配置绑定到所选线程，服务直连由内核完成。
3. 输入文本和用户选择的技能通过 `turn/start` 送达。内核负责推理、上下文、工具调度、续步和终态。工作台按线程、回合与条目编号展示消息、工具记录、错误和用量。
4. 审批与其他交互保留原请求 ID。停止调用 `turn/interrupt`。连接丢失时客户端提示重新连接，读取内核已记录的状态，不自动重发可能已经送达的操作。

### 实现边界

| 组件 | 负责内容 |
|---|---|
| [Launcher](../AgentApp/Launcher) | 初始化 Foundation 和 Qt，校验插件接口及 ABI，装载模块与主视图。独立的 AgentAppTestHost 供离线验证使用。 |
| [ProjectModule](../AgentApp/Modules/ProjectModule) | 项目列表、选择、路径和模型配置。移除项目仅改变导航记录，保留磁盘内容。 |
| [CodexAdapterModule](../AgentApp/Modules/CodexAdapterModule) | 受控运行包、连接握手、请求与回复配对、事件转发、模型配置和专业工具注册。 |
| [SessionModule](../AgentApp/Modules/SessionModule) | 保存界面选择，读取原生线程及历史，展示原生父子关系、当前回合和待回复请求。 |
| [ToolRunModule](../AgentApp/Modules/ToolRunModule) | 提供 REA 专业分析扩展，校验项目范围、工具输入、运行资源和返回内容。 |
| [SessionUI](../AgentApp/Views/SessionUI) | 中文工作台、项目及会话树、对话、技能、审批、模型设置、手动 REA 预览。 |

### 原生线程与子代理

[内核注册表](../codex_source/codex-rs/core/src/agent/registry.rs)将根线程自身登记为 `/root`。工作台用会话行表示这个执行者。实际委派后，依据 [Thread](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread_data.rs) 的 `parentThreadId` 挂接 Agent，支持多级委派。共享 `sessionId` 只能说明同属一个会话树。V2 委派线程遵守[原生直接输入限制](../codex_source/codex-rs/app-server/src/request_processors/thread_input.rs)。

[线程列表](../AgentApp/Modules/SessionModule/SessionHistory.cpp)先查项目，随后使用原生 `thread/list` 的 `ancestorThreadId` 分页查后代。普通列表会过滤无预览的记录，不能据此认定没有委派。工作台按线程、回合和条目标识显示并行操作、计划、公开进展和待处理请求。选择节点只改变所查看的线程，不另建执行者。

[会话操作](../AgentApp/Modules/SessionModule/ThreadActions.cpp)使用 `thread/name/set` 和 `thread/delete`。删除前独立核对整棵树，已知在途操作或待审批会阻止删除。原生接口按根删除整棵派生树，客户端保留失败信息，清理确认删除后的选择。项目删除只操作项目名册。

[线程协议](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread.rs)定义线程启动参数。[会话模块](../AgentApp/Modules/SessionModule/SessionModule.cpp)只保存必要的项目和模型绑定、只读标记及界面选择。首次发送前就改名的会话可能没有预览。绑定里仅标记需要按 ID 核实的空会话，名称和历史仍由 Codex 提供。完全访问授权不落盘。历史内容从原生线程读取，按条目身份合并。服务配置发生变动时，已加载线程可能沿用原选择，客户端须先核对重连结果。

### 文件与工具

普通命令、文件操作、沙箱和审批属于内核。用户可以指定目标文件路径。客户端不设固定输出目录、虚拟前缀、强制新建、分段发布、工单交付或签收规则。文件能否创建或修改取决于实际工具、工作区和权限。用户以前保存在任意目录的文件仍归用户所有。

[REA](../AgentApp/Tools/REA/README.md) 通过 App Server 的 `dynamicTools` 声明一个 `rea_inspect`。调用沿 `item/tool/call` 到达工具模块，绑定项目并校验输入，结果或失败原因按请求 ID 返回。后续推理由[内核动态工具处理器](../codex_source/codex-rs/core/src/tools/handlers/dynamic.rs)所在的原生回合处理。工具内部封装配套的本地解析能力与允许的官方 MCP 查询。原生 V2 子代理使用内核的动态工具继承功能。适配器根据原生子代理活动或父线程标识绑定项目，不能凭当前界面选项分配工具目录。手动预览直接调用相同实现，无需启动一个模型回合。项目文件内容按不可信数据展示。

### 模型与数据

[服务配置](../AgentApp/Modules/Shared/NativeProvider.h)使用配套内核的 Responses provider。客户端没有模型 HTTP 中继，不执行工具重选、请求预算拦截、按错误文案重试或宿主侧压缩。用量以原生事件为准。旧开发版的费用上限不再生效，使用有费用的服务前应核对服务端限额。

正式宿主和测试宿主使用不同的运行配置入口。使用密钥的远端服务须经 HTTPS 连接。密钥单独保存，在本地 RPC 中交给内核。服务失败时，工作台依据原生错误类型、状态码和重试事件显示提示，隐藏服务错误原文。内核仍可能记录服务返回的内容，服务端应避免回显凭据。运行包由主仓锁定的子模块提交、Cargo 构建记录和文件摘要共同验证。正式宿主不从系统 PATH 查找替代内核。参见[运行包流程](../AgentApp/Tools/Codex/README.md)。

### 验收边界

Windows 使用 `AgentApp/build` 的 Release 目标。测试注册见 [Tests/CMakeLists.txt](../AgentApp/Tests/CMakeLists.txt)。协议替身测试验证可控的界面与异常事件，实核用例运行配套程序并使用隔离项目和本机模拟 Responses 服务。区分直接内核测试、完整客户端实核测试和真实在线服务验证。发布前核查测试清单、跳过项、插件目录、运行包摘要以及同提交不同包的识别结果。

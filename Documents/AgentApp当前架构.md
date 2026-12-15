# AgentApp 当前架构

这份文档按可运行的工程说明状态归属、调用路径和验证方式。[第一版架构设计](GameSproutAgent-第一版架构设计.md)保留原规划及当时的部署记录。产品操作见[原生开发流程](AgentApp原生开发流程.md)，维护本仓库的分工见[开发组分工与验收](AgentApp开发组分工.md)。

## 从用户发出请求到收到结果

```mermaid
flowchart TD
    UI["Qt 工作台"] --> Session["会话和职责目录"]
    Session --> Gate["项目执行位"]
    Session --> Direct["直接开发任务"]
    Session --> Ticket["协作工单和依赖"]
    Gate --> Adapter["Codex 协议适配"]
    Adapter <--> Native["GameSproutCodex app-server"]
    Native --> Relay["模型中继"]
    Config["项目与模型设置"] --> Gate
    Config --> Budget["宿主发布绑定与策略"]
    Budget --> Relay
    Relay --> Provider["本地服务或远端 API"]
    Adapter --> Tools["宿主授权和工具执行"]
    Tools --> Proof["构建回执和文件快照"]
    Proof --> Direct
    Proof --> Ticket
    Ticket --> Sign["独立验收和最终版本核对"]
    Sign --> Requirement["需求状态和候选验收"]
    Direct --> Requirement
    Spec["立项规格修订"] --> Requirement
    Spec --> Adapter
    Requirement --> UI
```

图中的箭头表示业务数据的流向。Launcher 通过注册表装载 **11 个业务 Module 和 7 个业务 View**。共享查询、策略和识别逻辑在现有工程内复用。宿主先检查插件 API 版本和公共接口指纹，再取得实例。独立部署条件见[插件开发规范](AgentApp插件开发规范.md)。

## 谁保存什么

| 业务模块 | 决策和记录 | 调用方不能据此推断的事项 |
|---|---|---|
| [ProjectModule](../AgentApp/Modules/ProjectModule) | 项目根、附加目录、输出目录、模型配置和全局执行方式 | 并行不保证模型服务有空余容量 |
| [SessionModule](../AgentApp/Modules/SessionModule) | 常驻会话名册、职责、模型选择、原生线程绑定和自动派单进度 | 会话空闲不代表工单已签收 |
| [ProjectExecutionModule](../AgentApp/Modules/ProjectExecutionModule) | 执行位、排队、提交与中断恢复 | 进入执行位不代表模型已经收到请求 |
| [AgentTaskModule](../AgentApp/Modules/AgentTaskModule) | 临时子任务、需求索引、冻结的项目规格和用户对候选的确认 | 子任务声明不能证明执行已经开始，单张签收也不能证明整项完成 |
| [AgentRunModule](../AgentApp/Modules/AgentRunModule) | 任务运行、子线程回合、事件和结果 | 单次执行结束不能证明项目集成成功 |
| [CollaborationModule](../AgentApp/Modules/CollaborationModule) | 工单、依赖、修订、直接任务流程及签收历史 | 交付不能代替发单方验收 |
| [CodexAdapterModule](../AgentApp/Modules/CodexAdapterModule) | 原生请求与事件、角色绑定、工具路由、文档交付编排 | 模型输出文字不能充当真实工具回执 |
| [ContextBudgetModule](../AgentApp/Modules/ContextBudgetModule) | 模型路由、上下文预算、使用量、请求排队与投影 | 本地估算不能当作提供方账单 |
| [ApprovalModule](../AgentApp/Modules/ApprovalModule) | 审批请求和决定 | 一次许可不扩大职责目录 |
| [ToolRunModule](../AgentApp/Modules/ToolRunModule) | 工具参数和授权复核、文件与隔离命令执行、回执 | 缓存结果不能证明已重新执行 |
| [ChangeSetModule](../AgentApp/Modules/ChangeSetModule) | 交付文件快照 | 快照通过验收后，磁盘上的源码仍可能继续变化 |

工作台由 ProjectUI、HierarchyUI、SessionUI、AgentInspectorUI、CollaborationUI、ApprovalUI、ConsoleUI 组成。主会话和职责会话可使用不同配置，窗口跟随各自选定的模型。临时子任务还有单独的预算限制。GameSproutCodex 负责原生线程、推理循环、历史和工具事件。AgentApp 负责业务授权和交付。参见[内核复用审计](GameSproutCodex能力审计-2026-12-15.md)。

## 跨模块约定

### 执行方式与模型请求

项目模块保存全局 `executionMode`。预算模块启动时取得有效值，订阅设置变化，将版本 1 的 `executionPolicy` 与会话绑定写到同一份 `budget/sessions.json`。中继按 `mode` 选择串行或并行，缺失或不识别时保守串行。中继调度无需解析 `projects.json`。用户切换模式不会取消已经开始的回合。同线程互斥、本地服务容量和审批归属仍分别检查。

排队的请求会在准入前复核当前策略。如果宿主无法发布变更，预算模块暂停旧中继，后续绑定时重试发布。策略发布和模型服务可用性是两个独立的检查点。

[费用台账](../AgentApp/Modules/ContextBudgetModule/task_usage.py)在付费请求或设有限额的请求发出前，为每次尝试独立登记任务、日期、预留金额和重试标记。同一数据目录的中继通过 SQLite 事务串行核对准入，网络请求在事务外进行。可确认未发出的请求释放预留。收到回执后先同步写入 `provider-usage.jsonl`，再提交预留变更。若进程中断，下次准入从流水尾部按尝试标识核对，未确认用量继续占额。界面分列已计价金额和未确认预留，二者不可混作服务商账单。备份或恢复费用记录时需一起保存流水与对应的 `.holds.sqlite3` 数据库。

### 会话、工单与回合

直接开发可以在单个会话中完成，不需要先派单。跨会话协作由工单标识关联发单方、接单方、修订和交付版本。调度器通过宿主工单记录判断执行资格，模型只看所属会话允许访问的收件信息。启动时隔离可识别的异常工单及受影响的依赖，保留原始文件和调度信息。修复原件后重新启动可重新判定。

工单模块通过[只读会话名册](../AgentApp/Modules/Interface/ISessionRoster.h)查找同一项目的成员，只取得上级会话、线程和职责目录。会话调度从工单台账快照按编号查找请求，再核对参与者身份。工单模块与会话调度仍需交换信息，双方各自维护自己的状态。

任务、运行记录和执行回放分别按记录核对身份与状态。损坏记录留在原位置，阻止同名补写。回放快照与待合并事件按回合共同隔离，正文按需读取。工作台从恢复接口汇总受影响的类别、数量和定位信息。修复原件后重启重新核对。基础目录无法可靠访问时仍停止加载。

### 工作台查询

会话树、会话页状态和 Agent 详情都通过 [SessionActivity](../AgentApp/Modules/Shared/SessionActivity.h) 按会话、父线程、父回合选取任务，通过任务 ID 关联运行记录。子 Agent 的回合 ID 与父回合不同。某个任务尚无执行记录时，视图仍能展示任务。快照只使用内存台账，界面刷新后重新获取，不保存另一份任务状态。

时间线保留完整事件序列，按页显示合并后的工具回执。新事件到达时，跟随最新记录的页面随之更新，正在回看的旧页保持原位置。时间线只追加内容时复用已有文本块，整页替换和详情更新时先写完文档再排版。

### 工作区与证据

[WorkspaceBinding](../AgentApp/Modules/Shared/WorkspaceBinding.h) 统一工作区元数据路径和身份读取。准备工作区时确定项目根、接单会话和可写目录。工具执行时将调用身份与绑定重新核对，构建证明再核对工作区 ID、工单修订、实际调用和输入清单。用户指定位置优先于项目输出目录，临时命令目录另行管理。

对于同源多单开发，最后签收前在后台核对当前输入和验证目标。如果验证后改动源码，须针对当前候选重新验证。已单独派出的验证任务必须提供自己的测试回执。签收时重新检查回合是否有效、相关工单和项目路径有无变化。详见[集成验收](../AgentApp/Modules/Shared/IntegrationAcceptance.h)。

独立验证把必须通过的目标与成功证据分开保存。真实测试即使首次失败，也按构建系统、模式和目录登记目标。交付和验收时检查同一候选上的全部目标，其他目录的成功不能抵消失败。协议适配器用会话、线程、回合和调用标识区分原生执行，保留原调用标识核对构建清单。同一执行的相同回执只计一次，冲突回执不能证明通过。

### 文档交付

[输出策略](../AgentApp/Modules/CodexAdapterModule/OutputPolicy.cpp)确定本回合可用的发布方式和目标。[历史恢复](../AgentApp/Modules/CodexAdapterModule/DocumentHistory.cpp)从过往事件重建文档记录。[文档交付](../AgentApp/Modules/CodexAdapterModule/DocumentDelivery.cpp)管理分段进度、草稿读写顺序和发布回执。协议适配器负责收发请求、核对回合与权限、转交工具。正式发布仍需工具执行成功。用户看见的文件卡片指向实际交付结果。模型文字、部分草稿和失败回执都不能使工单自动签收。

### 报告任务怎样使用多个工具

受保护的输出任务在收集资料时可以一次提交最多八个不同的只读查询。可用范围取自当轮已授权的工具，输出文件是否分段不改变这个范围。中继先检查完整回复，再将原始调用交给 GameSproutCodex。原生执行器可以根据 MCP 的 `readOnlyHint` 并发读取，宿主按调用编号逐条返回结果。文件发布和命令导出仍须各自单独提交。

如果各项单独可用、组合方式不合规，而且中继能够证明整批尚未执行，可以通过[原生拒绝回执](../AgentApp/Modules/ContextBudgetModule/tool_rejection.py)让同一线程重新选择一次。纠正请求仍消费任务额度，必须通过回合身份、菜单和预算检查。已执行的操作不因这份回执而重放。流不完整、授权无效或无法核对调用身份时停止。验收以宿主保存的实际工具结果和发布文件为准。

## 项目需求如何跨会话追踪

1. [项目规格](../AgentApp/Modules/Shared/ProjectSpecification.h)按项目保存正文、验收条件和计划。保存时检查预期修订，先归档旧修订，再原子替换当前版。[会话模块](../AgentApp/Modules/SessionModule/SessionModule.cpp)在用户提交新需求时读取修订，早于会话启动和调度排队。修订 0 表示立项时未设置规格，后续新增规格不改变该任务。任务引用的历史版本不可用时报告错误。
2. [会话任务记录](../AgentApp/Modules/CollaborationModule/SessionWork.cpp)使用工作键区分同一线程的多次开发。原生首回合绑定后保留其身份。后续工作替换活动位置时归档前一项。工单按可信来源和父子链分组，手动工单缺少来源时只关联其自身和后代。
3. [需求接口](../AgentApp/Modules/Interface/IProjectRequirements.h)是任务模块提供的宿主能力。项目变更通知使对应索引失效。分页和单条查询按立项修订展示历史进展、签收、独立验证和候选。确认记录绑定项目、需求和候选摘要。历史完成状态只描述当时的交付。
4. [继续原任务](../AgentApp/Modules/CodexAdapterModule/RequirementContext.cpp)沿用原会话和原生回合协议。界面只提交需求标识。会话模块核对活动工作，协议模块在执行前重新校验，模型收到有界的原请求、证据和立项规格。规格正文仅作为用户数据。
5. [独立复验](../AgentApp/Modules/CollaborationModule/Verification.cpp)根据同源实现交付检查已有验证工单，保留上一版交付和签收历史。最终集成校验在后台检查同一候选能否覆盖全部目标。独立测试必须由相应的验证工单出具。

### 规格如何贯穿首派、续作和恢复

[协议适配器](../AgentApp/Modules/CodexAdapterModule/RequirementContext.cpp)在准入后复核项目、会话和线程，按冻结修订读取归档。已有直接任务、同源工单、依赖工单和原任务续作优先使用各自可信来源。模型不能指定宿主的修订参数。无原生来源的手工新建工单在创建时读取规格。

[原生回合绑定](../AgentApp/Modules/CodexAdapterModule/NativeSpecBinding.cpp)只保存身份、修订、前序回合和输入摘要。宿主在提交前暂存，按启动通知或请求响应中的回合号确认，重复事件幂等。恢复时，若本地只有待确认记录，需同时核对恢复中的执行位、上一个回合、唯一新增的原生回合和用户输入。还原协调者的首派来源不授予额外的文件写入权限。缺少可信来源时禁止首派，不能靠相似文本或新规格推测。

### 查看交付后工作区有无变化

[项目需求窗口](../AgentApp/Views/ProjectUI/ProjectRequirementsDialog.cpp)对选中需求自动核对，用户也能点击“重新核对”。[任务模块](../AgentApp/Modules/AgentTaskModule/ProjectRequirements.cpp)先记录项目根目录、候选及采信的构建回执，再将这些值交给后台核验。切换选择后，旧回调不能更新当前需求。

| 本次工作区核对 | 含义及确认行为 |
|---|---|
| 一致 | 可见源码文件的相对路径和 SHA-256 与已采信的构建输入清单一致。用户确认前会重新扫描并校验需求、根目录和候选。 |
| 已变化 | 文件有新增、删除或内容变化。历史验收保留，需重新验证或恢复已验收文件后重新核对。 |
| 无法核实 | 缺少可核对的候选、证明不匹配或无法完整读取输入。不能据此确认。 |
| 不适用 | 纯调研、报告等无需源码验证的交付沿用原来的确认流程。 |

[构建输入核验](../AgentApp/Modules/Shared/RequirementWorkspace.h)按执行修订和调用查验清单。同一工单可以有多个目标，但每个执行修订只保存一份输入清单，多工单按最终集成证明采信的各工单末次回执核对。每次核对共享一次源码扫描。核对只说明采样时可见文件的状态，排除的文件及空目录不在比较范围内。它不会启动构建、调用模型或持续监控外部编辑。

## 工作区与平台

[工作区访问协调](../AgentApp/Modules/Shared/WorkspaceAccess.h)按规范化路径持有系统范围锁。协作账本、写入目标和交付快照各自保护所需范围，同目录的无关文件可并行处理。同一账户下使用该机制的宿主进程彼此协调。外部编辑器和其他机器仍需靠文件版本复核发现变化，发生冲突时重新读取和处理，宿主不自动合并内容。

[平台能力](../AgentApp/Modules/Shared/PlatformCapabilities.h)区分不启动进程的查询和实际隔离探测。启动程序存在仅说明具备探测入口。查询不会访问模型服务，隔离命令仍须在运行时校验工作目录、权限和工具链。

## 离线验证入口

| 要核对的行为 | 测试或夹具 |
|---|---|
| 同项目切换串并行、重启恢复和中继排队 | [宿主恢复](../AgentApp/Tests/CheckExecutionRecovery.cmake)、[请求准入](../AgentApp/Tests/LocalAdmissionTests.py) |
| 任务与运行记录、选择历史回合 | `Agent.Tasks.Lifecycle`、`Agent.Desktop.TraceRoundsProtocol` |
| 费用中断、重启与重试额度 | `Agent.Context.UsageRecovery`、`Agent.Context.TaskUsage` |
| 异常任务、运行记录与回放隔离 | `Agent.Tasks.CorruptRecovery`、`Agent.Execution.HistoryRecovery` |
| 独立测试首次失败、跨目标与复验 | `Agent.Collaboration.WorkflowProof`、`Agent.Collaboration.IntegrationAcceptance` |
| 项目规格、需求分组、显式继续和修订隔离 | `Agent.Desktop.ProjectRequirements`、`Agent.Workflow.RequirementContext` |
| 排队期间修改规格、原生回合重启及首派 | `Agent.Workflow.RequirementDispatch`、`Agent.Workflow.RequirementRecovery` |
| 源码变化、缺少证明、确认前复核与切换需求 | `Agent.Desktop.ProjectRequirements`、`Agent.Collaboration.IntegrationAcceptance` |
| 持续追加、展开回执、翻页和刷新延迟 | [历史回放](../AgentApp/Tests/StoredTraceView.cpp)、[离屏负载回放](../AgentApp/Tests/UiReplayView.cpp) |
| 工作区文件、真实构建和输入变化 | [文件工具](../AgentApp/Tests/CheckTicketNamespace.py)、[交付输入](../AgentApp/Tests/CheckDeliveryInputs.py) |
| 文档发布、跨回合恢复和失败回执 | `Agent.Execution.OutputRouting`、`Agent.Collaboration.OutputLimitRecovery` |
| 异常工单和最终签收 | [损坏恢复](../AgentApp/Tests/CheckCorruptCollaboration.py)、[集成验收](../AgentApp/Tests/CheckIntegrationAcceptance.cmake) |
| 插件加载和旧接口拒载 | [插件测试](../AgentApp/Tests/CheckPlugins.cmake) |

以上测试使用隔离数据，模型交互由离线夹具提供。真实服务的费用、吞吐和模型生成质量需单独验证。需求跟踪覆盖宿主建档的直接任务和工单。普通聊天、未经过宿主的外部操作不自动形成验收记录。

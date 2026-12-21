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

图中的箭头表示业务数据的流向。Launcher 通过注册表装载 **11 个业务 Module 和 6 个业务 View**。共享查询、策略和识别逻辑在现有工程内复用。宿主先检查插件 API 版本和公共接口指纹，再取得实例。独立部署条件见[插件开发规范](AgentApp插件开发规范.md)。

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

工作台由 ProjectUI、HierarchyUI、SessionUI、AgentInspectorUI、CollaborationUI、ApprovalUI 组成。主会话和职责会话可使用不同配置，窗口跟随各自选定的模型。临时子任务还有单独的预算限制。GameSproutCodex 负责原生线程、推理循环、历史和工具事件。AgentApp 负责业务授权和交付。参见[内核复用审计](GameSproutCodex能力审计-2026-12-15.md)。

## 跨模块约定

### 谁确认一次操作已经生效

每个阶段有一个负责确认的模块。界面读取结果，中继在转发前复核约束，执行器在产生副作用前再次检查权限和身份。以下规则也适用于进程中断后的恢复。

| 用户操作 | 确认依据 | 无法确认时的处理 |
|---|---|---|
| 发出请求、转派或续作 | [任务意图](../AgentApp/Modules/Shared/TaskIntent.h)统一解释原请求和验收条件。直接任务与工单沿用各自来源、规格和权限 | 明确禁止的动作不得放行。新话题不能解除原任务暂停，重定向要有对应的排查方向 |
| 从草稿再次发送 | 会话保存草稿身份、正文、技能身份及原选区。取回只读，送达确认和显式放弃才移除原稿 | 位置或原词不符时提示重新选择。排队后技能失效要保留可恢复草稿 |
| 在已有任务的会话发新任务 | 原生回合确认后，会话才提交新任务归属。原生提交标识关联准备记录，线程和回合标识用于后续查询 | 明确拒发撤销准备。失联保留待核，恢复时先核对原生记录。历史第一页没有记录不足以证明拒发 |
| 再次运行失败的构建 | 工具执行器记录操作身份、目标、候选和结果。中继分别展示最近尝试、有效结果和未解决目标 | 执行情况不明时阻止重发。确认进程退出及租约清理后，保留原操作的中断记录，允许新调用重新验证 |
| 验收同一来源的多张工单 | 协作模块区分准备创建和已写入成员。需求投影按完整来源复核各项签收和实际源码 | 已写入的成员消失时冻结对应来源。核验被中断要保存原回合失败原因，不能据此签收或自动重新执行 |

### 原生运行与宿主边界

[提交与认领](../AgentApp/Modules/CodexAdapterModule/TurnSubmission.cpp)负责发送前复核、提交标识、原生认领和恢复时的唯一匹配。[回合收尾](../AgentApp/Modules/CodexAdapterModule/TurnCompletion.cpp)负责终态和核验中断。两者都通过会话和工单接口提交业务变化，原生回合结束后仍须等待宿主核验结论。

当[本地摘要](../codex_source/codex-rs/core/src/compact.rs)自身连续超窗时，裁剪前先按类别、调用编号、回合及历史序号识别成对的调用与结果。每次重试都要保有必要原件，装不下时以超窗结束。重试成功后将摘要放在本轮受保护的工具记录之前，使隔离工单中继从用户消息边界取上下文时仍能看到执行事实。恢复记录不会触发工具再次执行。

每个提交、执行和自动纠正都只有一个发起方。GameSproutCodex 提供线程、工具调度、压缩和持久化。AgentApp 通过 App Server 取回事实，补充项目范围、业务身份和用户验收。参见[七阶段去重验收](../openspec/changes/transfer-agentapp-runtime-to-codex/verification-gs-native-7.md)、[原生能力移交](../openspec/changes/transfer-agentapp-runtime-to-codex/verification.md)及[前期接入记录](../openspec/changes/use-gamesproutcodex-native-runtime/verification.md)。

- **会话历史**　[原生历史读取](../AgentApp/Modules/CodexAdapterModule/NativeHistory.cpp)恢复时排除内嵌回合，按每页 50 轮取回合头，逐轮按页读取条目。对话、文件卡片和执行回放共享游标。翻页不发起推理。待核工单可独立补查旧回合终态，存在未确认的宿主事件时可跨页核对唯一性。缺少证据时不重发。原生历史和工单查询均不另建 SQLite 镜像。
- **失败回合**　GameSproutCodex 的回合终态决定本轮是否完成。一次工具失败可以在本轮内纠正，已有成功回执也不能证明整轮完成。[会话模块](../AgentApp/Modules/SessionModule/SessionModule.cpp)和[协议适配器](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp)将已确认的失败按回合投影为一条只供显示的 `turn_failure`。首屏、实时通知和历史翻页共用回合标识。发送下一条消息只清除当前状态栏。部分答复保留在原处，正文中的文件名不能充当发布凭证。
- **失败后追问**　同一线程的下一轮通过原生 `additionalContext` 获得 `previous_turn_outcome`。只问原因时，本轮使用历史事实作文字答复，工具菜单为空，保留未完成任务和文档进度。宿主只提供能从终态和回执核实的事实。未知原因、尚未确认的操作和已完成的工作要分开，错误正文和工具输出不作为开发者指令。翻阅以前的失败回合不会改变当前回合的依据。
- **任务范围**　普通请求中提到分析或调研可以指导模型选取步骤。明确要求只读、仅验证或由工单限定范围时，宿主仍核对相应权限。显式续作从原生用户回合恢复任务，复核项目、会话、线程和来源回合。首轮确定原目标与规格，最近一次同任务尝试用于查找拒绝记录。解释性追问按独立提交计费，不会取代原任务。已完成或绑定冲突的受管任务不能借续作重新授权。
- **实时与回放**　树中的主 Agent 状态跟随当前会话。选择历史轮次只改变回放及该轮子任务的展示。对话区按当前线程和回合显示活动、最近回执和经过时间。分段暂存只代表已确认的分段，最终发布以发布回执为准。模型在中间步骤给出的公开进度与最终答复分开。
- **手动继续**　普通会话的最新一轮确认失败且可以发送时，工作台提供“继续任务”。有草稿、正在执行、查看历史页或有工单待处理时隐藏。点击时重新核对当前会话、线程和回合，按当前模型和权限发送一条“继续”。工单仍使用原有的工单恢复入口。
- **身份与审批**　按会话、线程、回合、调用四项归并工具事实。同一回合的重复通知只处理一次。命令审批由内核发起，工作台按原生请求展示、回应和结束，重试按独立请求核对。
- **Windows 本机命令**　[适配层](../AgentApp/Modules/CodexAdapterModule/CollaborationTools.cpp)按本轮身份、完全访问权限、工作目录、任务范围和内核确认的 PowerShell 路径决定是否授权。GameSproutCodex 提供 `exec_command`、`write_stdin`、进程编号、命令回执和中断。[中继](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)取内核声明与本轮授权的交集，转发调用前复核绑定。轮询只能引用本轮内核已登记的进程。已退出的进程仅允许读取尾部输出，撤权后不能继续使用旧编号。
- **工具纠正**　中继在下发调用前核对完整响应、工具声明、当前授权和调用身份。本轮不同进程的空轮询可一起交给内核，实际执行顺序和回执归并由内核负责。终端操作与其他受管工具混批时，逐项检查本轮声明、嵌套参数和授权范围。只有各项可单独提交、整批尚未放行且仅分组不当时，才请 GameSproutCodex 纠正一次。中继不拆批代执行，诊断分组只记工具名和次数。纠正期间保留已有进程和回执，不自动重放命令。进程退出后只允许读取尾部，授权代次或进程集合变化时旧凭据失效。撤权、取消、断流或预算限制均不得借纠正绕过。命令本身的非零退出码随原生工具结果返回。
- **命令环境**　[随包入口](../AgentApp/Launcher/WindowsCommandHost.cpp)位于独立的 `GameSproutCommandHost` 目录，文件名供内核识别 PowerShell 类型，该目录不加入搜索路径。入口通过[单次本地管道](../AgentApp/Modules/Shared/NativeCommandGrant.h)取得宿主核验的输出目录和映射盘身份。内核提供的线程和调用编号仅用于关联，外部环境不能指定输出目录。真实 PowerShell 在授权成功后启动，禁用用户配置，独立构造环境，创建子进程时绑定 Windows 作业对象。完全访问使用真实工作目录，作业对象负责结束进程树，不限制文件访问。工单、验证和受控导出仍使用各自受限工具，隔离环境故障时禁止切换到本机命令。
- **临时文件**　[CommandScratch](../AgentApp/Modules/Shared/CommandScratch.h)在受信输出目录的 `.agentapp-scratch` 下独占创建每次调用的目录和租约。后台任务按值保留原输出根和映射盘身份，清理时复查租约锁和目录身份。不能因为工作目录相同就复用另一回合的授权，也不能通过目录名猜测归属并删除旧文件。工作区枚举和工单证据排除临时区。
- **异常回收**　宿主在私有数据目录的 `command-scratch` 登记租约元数据。命令正常结束时释放临时区并删除对应登记。中断和撤权后，宿主根据命令进程的退出通知安排后台回收。重启时检查未完成的登记，保留仍被占用、映射变化或无法验证归属的目录。切换项目输出目录不改变在途命令的清理目标。
- **隔离执行**　Linux 和 WSL 的隔离进程在私有内存文件系统中使用 `/tmp`。最后一个进程退出时释放挂载。需要跨次核验的构建证明和插件保留在对应工单的数据目录。发布交付文件时在目标目录完成原子提交。
- **工具**　普通线程在 `thread/start.dynamicTools` 注册项目工具，恢复时使用内核持久化的定义。受限临时任务只注册获准的子集。模型当轮看到的工具受当前权限限制。宿主收到 `item/tool/call` 后复核绑定和当轮资格，未确认会话的请求即时拒绝。项目工具无需另启 HTTP 服务。
- **仅验证任务**　[任务授权](../AgentApp/Modules/Shared/TaskIntent.h)独立于流程模板。受限会话和测试角色只可读取授权范围并在隔离环境运行受管测试。执行新验证前标记对应目标待核。签收时核对[构建证据](../AgentApp/Modules/Shared/TicketBuildEvidence.h)、执行修订、工作区和源码版本。同一目标采用复验结果，其他未通过的目标仍须处理。
- **检索与模型**　[回执清单](../AgentApp/Modules/ToolRunModule/TicketReceiptIndex.h)按工作区与修订定位原件。清单不能代替原件，旧清单所列证据缺失时停止使用受影响修订。模型能力由内核 [models-manager](../codex_source/codex-rs/models-manager/src/model_info.rs) 解析。宿主传递模型标识和窗口配置，保留提供商协议转换、费用准入及工单材料选择。通用历史压缩交给内核，超窗时中继返回结构化错误，不另行裁剪重发。
- **超窗恢复**　[原生回合](../codex_source/codex-rs/core/src/session/turn.rs)收到结构化超窗拒绝时，单独标记当前窗口已满，保留服务累计用量。普通请求本步尚无输出、有可压缩历史且未被取消或抢占时，启用自动摘要的内核可先压缩再继续当前步骤一次。原有工具回执参与摘要，已执行命令不由宿主重发。压缩未成功或同一步再次超窗时停止。用户后续继续任务时，内核在接入新输入前检查窗口，重启后同样按原生线程恢复。
- **排队与取消**　项目决定执行资格、并发和让位。[普通会话输入](../AgentApp/Modules/CodexAdapterModule/NativeQueue.cpp)在确认内核手动模式后进入线程队列。取得执行位后重读条目，核对线程、条目与消息标识，再由内核取出并启动一次。在线确认和冷恢复都用 `queuedSubmissionId` 对应原生 `clientTurnId`。失联后旧准入失效，恢复时不可自动重提。工单回执仍按原生工具输出传递。
- **技能与计划**　自由文本由内核解析。主会话和职责会话可用 `$` 查询当前目录的[原生技能](../AgentApp/Modules/CodexAdapterModule/NativeSkills.cpp)。显式选择绑定技能路径和范围，提交时重新核对身份、目录和启用状态。计划进度来自 `turn/plan/updated`。宿主不扫描技能文件或拼接技能正文。
- **临时审阅**　[受限子任务](../AgentApp/Modules/CodexAdapterModule/NativeReview.cpp)通过实验字段 `isolatedParent` 绑定活动父线程和回合。内核负责单回合限制和随父回合关闭。宿主核对角色、工作目录和实际回执，在线程关闭或失联时归还执行位。正式工单、费用准入、审批、让位和验收仍归宿主。
- **经验**　[工具目录](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp)从工具定义提供可调整的读取参数。只有真实执行回执确认生效的值才能作为[提炼依据](../AgentApp/Modules/ContextBudgetModule/lesson_engine.py)。内核[分区记忆](../codex_source/codex-rs/app-server/src/request_processors/thread_memory.rs)按当前项目、线程、提供商、模型及授权范围读写。证据不足、过期或不匹配时不使用。通用共享记忆和后台模型提取保持关闭。

### 执行方式与模型请求

窗口、输出预留和输入余量见[共享策略](../AgentApp/Modules/Shared/ContextWindowPolicy.h)。预算模块仅为有效路由发布 `budgetPolicy`。远端使用配置的窗口，未设置时采用远端默认值。未探测出本地容量时普通会话使用内核默认值，子任务仍受自己的预算限制。实测容量只能收窄当前窗口。显式配置在重启后先失效，重新绑定前禁止发出请求。

项目模块保存全局 `executionMode`。预算模块启动时取得有效值，订阅设置变化，将版本 1 的 `executionPolicy` 与会话绑定写到同一份 `budget/sessions.json`。中继按 `mode` 选择串行或并行，缺失或不识别时保守串行。中继调度无需解析 `projects.json`。用户切换模式不会取消已经开始的回合。同线程互斥、本地服务容量和审批归属仍分别检查。

排队的请求会在准入前复核当前策略。如果宿主无法发布变更，预算模块暂停旧中继，后续绑定时重试发布。策略发布和模型服务可用性是两个独立的检查点。

[费用台账](../AgentApp/Modules/ContextBudgetModule/task_usage.py)在付费请求或设有限额的请求发出前，为每次尝试独立登记任务、日期、预留金额和重试标记。同一数据目录的中继通过 SQLite 事务串行核对准入，网络请求在事务外进行。可确认未发出的请求释放预留。收到回执后先同步写入 `provider-usage.jsonl`，再提交预留变更。若进程中断，下次准入从流水尾部按尝试标识核对，未确认用量继续占额。界面分列已计价金额和未确认预留，二者不可混作服务商账单。备份或恢复费用记录时需一起保存流水与对应的 `.holds.sqlite3` 数据库。

预留库只接受当前版本。原生流式请求在输入计数前就可能因核对纠正记录而访问预留库，其他请求也可能在计数后的费用预留阶段被拦截。版本不匹配时，中继报告实际版本和要求版本，停止推理，保留原账。只有计数过程本身失败才提示“输入计数失败”。应用不会自动迁移或重置账本。

需要另开新账时，先退出 AgentApp，确认没有在途请求，成对归档并核验 `budget/provider-usage.jsonl` 和 `budget/provider-usage.jsonl.holds.sqlite3`。新账从零开始统计，旧账中的未确认费用仍需单独核对。

### 模型连接与失败处理

一次普通推理从查询窗口、计数到连接模型服务，共享一次额外建连机会。[中继](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)只在当前 HTTP 请求尚未发送且连接异常可能恢复时使用这次机会。重连沿用原截止时间，取消、证书校验失败和已核销的工具纠正请求不会触发重连。用户设置的重试上限为 0 时禁用重连，正数上限由[任务台账](../AgentApp/Modules/ContextBudgetModule/task_usage.py)与原生工具纠正共同核对。建连本身不生成推理费用回执。

进入 HTTP 发送阶段后，中继不能保证服务商没有处理请求。发送结果不明时保留未核实占额，收到部分响应时不执行残缺调用。普通提供商保持关闭整次请求及流的自动重放。GameSproutCodex 继续负责原生推理循环、回合终态、工具执行和一次性纠正。

中继用 `phase` 描述故障发生阶段，`delivery` 说明最后一次推理请求是否送达。预检失败时即使已收到计数服务的响应，推理请求也可能尚未发送。[回合结果](../AgentApp/Modules/CodexAdapterModule/NativeTurnOutcome.h)只读取结构化事实，不能由模型服务的自由文本推断费用、允许重放或确认任务成功。

工单输出中断时，只有受管中继完整收到响应、确认没有放行本批工具并给出结构化终态，才可能获得自动接续资格。适配器按原生线程、回合、调用和成功回执逐一核对。只有错误文字、已向下游开流且无法证明终态、存在未核实调用或用户停止时，不走这条路径。调度器先检查原单是否已交付、签收或退回，再决定是否在同一修订内接续一次。它沿用原生线程和既有回执，不把已执行的命令作为队列重新提交。

接续首个推理请求与建连恢复、原生工具纠正共享重试额度。[任务台账](../AgentApp/Modules/ContextBudgetModule/task_usage.py)在费用预留事务中核对来源回合和目标回合。发送结果未知时保留占额，重启不能使同一来源重新获得接续机会。

离线验收使用 `Agent.Context.NativeTurnFailure` 检查冷启动、输入草稿和手动继续。[回放脚本](../AgentApp/Tests/CheckNativeTurnFailure.py)的 `--rollout` 只读取失败回合的工具分批和逐项成败，用隔离样本和本机回环服务替换项目文件与在线模型。默认验证重启后追问，`--warm` 验证同一进程立即追问，`--recover` 验证仅断开一次后在原回合完成。每条路径都核对工具回执，避免重复执行。

[原单只读检查](../AgentApp/Tests/CheckOriginalDispatch.py)用于已接单、执行受阻、尚无交付的现场。它只把所选工单的完整原始文件、同号调度及回合记录交给隔离的 `AgentAppTestHost`，在空工作区检查状态、拒签和拒绝目标确认，前后比对源记录摘要。该检查没有模型或原项目执行权限，结果须与实际交付验收分开记录。

### 会话、工单与回合

工作区的[工具声明](../AgentApp/Modules/Shared/TicketTools.def)同时供宿主注册、工作流分权和预算中继使用。直接执行的会话用自身工作区，工单执行用已接单的修订。两者共用分组校验，不互借身份或权限。宿主把实际注册的能力交给中继，中继再与工作区、阶段和工具菜单取交集。模型不能提交或修改分组授权。请求中的 `parallel_tool_calls` 向模型表达偏好，不能授予执行权限，也不能保证提供商只返回一项调用。

执行类别决定如何核验范围，分组类别决定提案能否合批或撤回重选。文件查询沿用工作区的读取权限，`Inspect` 对主文件和对比文件都核验职责目录。两者都可以声明为 `Query`。新增工具时在同一份声明中指定处理器和分组，接入参数定义及执行实现，不再另列混批例外。

| 分组类别 | 执行前的处理 |
|---|---|
| `Query` | 阶段允许时可将互相独立的只读查询合批。 |
| `Serial` | 在已绑定的执行工作区内，一项此类操作可以和独立的查询一同提出。该操作也占用一个批次名额。 |
| `Single` | 必须单发。若误与其他可撤回操作合批，先拦下整批，核实尚无调用下发后可交给原生回合重选一次。 |
| `Exclusive` 或未能核实 | 不因混批获得重选资格。执行仍需通过各自的宿主检查。 |

同一批的总数上限由 [WorkspaceBatch](../AgentApp/Modules/Shared/DocumentLimits.def) 定义。中继在放行前检查完整响应、调用身份、参数和已有执行记录，保留每一项的原始调用编号。合法组合不消耗原生纠正机会。独立核验、工作流转换和原生终端各自的约束继续生效。

[原生调度](../codex_source/codex-rs/core/src/tools/parallel.rs)依据注册能力决定并发和互斥。[动态工具](../codex_source/codex-rs/core/src/tools/handlers/dynamic.rs)可以并发到达宿主。[适配器](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp)复用工单工作区队列，当前操作回执完成后才受理下一项，每次出队重新核对有效回合和工作区授权。互斥只防止同时访问同一工作区，不保证模型列出的顺序。后一步需要引用前一步结果时，必须等到前一步回执再提出。单项失败按原调用编号返回内核。

可撤回的组合在放行前由[流校验](../AgentApp/Modules/ContextBudgetModule/tool_rejection.py)核对事件、终态、调用参数和本轮已用身份。完整且未下发时，中继在预算允许的情况下用一次性凭据交给[原生客户端](../codex_source/codex-rs/core/src/client.rs)重选。重选只允许一项新的操作或一段说明，仍须核验当前权限。原提案不拆分、不写成已执行回执。缺少证据、身份冲突或投递状态不明时停止自动重发。错误文案不参与调度决策。

同一回合中，变更调用编号或进度说明不能重复提交已经执行过的命令。若模型要求复验同一构建，须有该次构建之后的成功编辑回执，且文件当前摘要仍与回执一致。新建和读取同一文件有先后依赖，须分开请求。

验收时分别核对三段证据。只看回合最终状态会漏掉原调用被丢弃的情况。

| 验收入口 | 通过条件 |
|---|---|
| [策略测试](../AgentApp/Tests/RecoveryPolicyTests.py)与[中继测试](../AgentApp/Tests/CoordinatorOutputTests.py) | 合法组合在普通及流式响应中保留原始标识和参数，不追加推理。显式依赖须在放行前识别，越权请求不能借重选执行。 |
| [原生内核测试](../AgentApp/Tests/CheckNativeToolRecovery.py) | 逐项核对调用和回执，下一次推理可见完整历史。合法批次不能丢弃原调用后只执行一项。 |
| [宿主派单测试](../AgentApp/Tests/CheckDispatchDelivery.py) | 同一工作区无重叠执行，单项失败有对应回执，交付可签收，重启后不重复写入。 |

核对现场时可为原生内核测试传入两组 `--incident <rollout.jsonl> <回合ID>`。加 `--facts-only` 只读核对同一委托、修订、收件及失败记录。完整回放另传 `--exe` 指向配套内核和 `--scratch` 指向独立目录。被拦下的调用没有进入历史，回放按记录中的工具种类和数量重建离线参数，不能据此宣称复原了原始参数、流事件或先后次序。

工单的[交付范围](../AgentApp/Modules/Shared/TicketDeliveryScope.h)由宿主按项目设置、原始委托和接单会话职责核实。标题和验收条件只能缩小可交付范围。无可用目标时，派发状态记录受阻原因，接单状态与已交付版本保持不变。主会话可通过 `collaboration_inbox` 查看同一修订的 `execution_blocker`。模型正文和原生回合完成事件都不能代替交付、审核与签收回执。

直接开发可以在单个会话中完成，不需要先派单。跨会话协作由工单标识关联发单方、接单方、修订和交付版本。调度器通过宿主工单记录判断执行资格，模型只看所属会话允许访问的收件信息。启动时隔离可识别的异常工单及受影响的依赖，保留原始文件和调度信息。修复原件后重新启动可重新判定。

工单模块通过[只读会话名册](../AgentApp/Modules/Interface/ISessionRoster.h)查找同一项目的成员，只取得上级会话、线程和职责目录。会话调度从工单台账快照按编号查找请求，再核对参与者身份。工单模块与会话调度仍需交换信息，双方各自维护自己的状态。

宿主保存任务与运行身份等业务记录。[执行回放](../AgentApp/Modules/AgentRunModule/AgentHistoryStore.cpp)在内存中按回合归并事件。重启后从原生线程按需读取正文，不另存回放快照和待合并日志。临时隔离线程没有可供恢复的原生正文，验收只采信实际留存的业务凭据。工作台汇总受影响的类别、数量和定位信息，基础目录无法可靠访问时停止加载。

### 工作台查询

会话树、会话页状态和 Agent 详情都通过 [SessionActivity](../AgentApp/Modules/Shared/SessionActivity.h) 按会话、父线程、父回合选取任务，通过任务 ID 关联运行记录。子 Agent 的回合 ID 与父回合不同。某个任务尚无执行记录时，视图仍能展示任务。快照只使用内存台账，界面刷新后重新获取，不保存另一份任务状态。

时间线保留完整事件序列，按页显示合并后的工具回执。新事件到达时，跟随最新记录的页面随之更新，正在回看的旧页保持原位置。时间线只追加内容时复用已有文本块，整页替换和详情更新时先写完文档再排版。

[命令卡片](../AgentApp/Views/SessionUI/TraceCommandCard.cpp)默认用一行显示命令摘要。展开命令可查看原文和工作目录，结果单独展开，复制命令使用原始记录。[执行过程](../AgentApp/Views/SessionUI/TraceWorkspace.cpp)在滚动区上方列出当前 Agent、本轮仍在执行的命令。用户翻页后仍可按调用标识定位到原卡片。命令结束后自动移出列表，历史回放期间隐藏实时入口。

运行栏显示选中命令的最新输出。命令自行报告的百分比或计数随输出更新，没有进度数据时不推算完成比例。可见的计时器依据命令开始事件显示已用时间，缺少开始时间时省略计时。

[对话记录](../AgentApp/Views/SessionUI/ConversationTranscript.cpp)在已绑定回合的用户消息旁提供“查看执行过程”。点击时按会话、线程和回合核对已有记录，打开对应的主 Agent 时间线。记录缺失时显示提示，始终保留原会话和草稿。临时子 Agent 重启后可查看的内容取决于留存的任务状态和回执。

### 工作区与证据

构建和验收共用[源码筛选规则](../AgentApp/Modules/Shared/TicketSourceRules.def)。工作副本按文件及其父目录生成，单独的空职责目录不属于输入。输出报告与源码分开计算。中继的[执行证据](../AgentApp/Modules/ContextBudgetModule/execution_facts.py)按构建系统、模式、工作目录和候选判断结果是否仍然有效。[进程准入](../AgentApp/Modules/ContextBudgetModule/process_admission.py)另行检查原始调用状态。一次新的超时须显示在最近尝试中。外部修改、改回或文件不可读后都要重新核查原件。

[WorkspaceBinding](../AgentApp/Modules/Shared/WorkspaceBinding.h) 统一工作区元数据路径和身份读取。准备工作区时确定项目根、接单会话和可写目录。工具执行时将调用身份与绑定重新核对，构建证明再核对工作区 ID、工单修订、实际调用和输入清单。用户指定位置优先于项目输出目录，临时命令目录另行管理。

对于同源多单开发，最后签收前在后台核对当前输入和验证目标。如果验证后改动源码，须针对当前候选重新验证。已单独派出的验证任务必须提供自己的测试回执。签收时重新检查回合是否有效、相关工单和项目路径有无变化。详见[集成验收](../AgentApp/Modules/Shared/IntegrationAcceptance.h)。

独立验证把必须通过的目标与成功证据分开保存。真实测试即使首次失败，也按构建系统、模式和目录登记目标。交付和验收时检查同一候选上的全部目标，其他目录的成功不能抵消失败。协议适配器用会话、线程、回合和调用标识区分原生执行，保留原调用标识核对构建清单。同一执行的相同回执只计一次，冲突回执不能证明通过。

### 文档交付

[输出策略](../AgentApp/Modules/CodexAdapterModule/OutputPolicy.cpp)确定本回合可用的发布方式和目标。[历史恢复](../AgentApp/Modules/CodexAdapterModule/DocumentHistory.cpp)从过往事件重建文档记录。[文档交付](../AgentApp/Modules/CodexAdapterModule/DocumentDelivery.cpp)管理分段进度、草稿读写顺序和发布回执。协议适配器负责收发请求、核对回合与权限、转交工具。正式发布仍需工具执行成功。用户看见的文件卡片指向实际交付结果。模型文字、部分草稿和失败回执都不能使工单自动签收。

[本轮输出位置](../AgentApp/Modules/Shared/OutputIntent.h)从当前项目设置开始。列举历史产物、引用输入文件和描述核验结果都不能替换本轮目录。用户明确给出的目录只作用于当前任务，单独指定文件名时沿用项目目录设置。模型的工具参数不能扩大这个范围。实际创建文件前，宿主仍须核对会话权限、目标目录、文件名和已有草稿。

项目外的交付目录独立于源码职责目录。普通会话与工单共用 `@output/` 表示获准的输出位置。[工单范围检查](../AgentApp/Modules/Shared/TicketDeliveryScope.h)依据项目保存的配置、原任务和当前修订确定可用前缀。适配层将逻辑路径交给模型，实际输出根和驱动器身份由宿主绑定。该前缀仅用于结构化发布及交付引用，不加入会话工作目录、构建输入或命令的可写根。

项目有职责子会话时，主会话保留协调职责。在用户明确要求保存文档的直接回合，宿主核实会话、线程、用户请求和项目外输出目录后，可向主会话开放 `create_file`。该权限只允许在绑定范围内新建文件，原生工作区仍为只读。派单、审核、核验或恢复其他回合时不能继承该授权。

工单发布和交付是两个步骤。发布只新建文件。[交付归档](../AgentApp/Modules/CollaborationModule/DispatchWorkspace.cpp)核对接单方、工单号、修订、输出目标、成功回执和文件摘要，快照保留 `@output/` 逻辑路径。验收按交付版本读取快照，后续更改项目配置不会把历史附件重新指向其他目录。交付文件本身不能替代工作流要求的构建或验证记录。

排查发送前被拦截的只读回顾消息时，可以将原文和项目输出目录以 JSON 对象 `{"messages":["原文"],"directory":"绝对路径"}` 通过标准输入交给 `AgentTaskIntentTests --replay-output-intent`。该检查要求保持只读、沿用项目输出目录、没有指定文件或修订对象。原文只用于本机验收，不写进测试夹具。工具纠正和实际发布另由 `Agent.Context.OutputBatch`、`Agent.Context.NativeOutputBatch` 覆盖。

### 工具参数错误后怎样继续

对单个已授权的只读调用和彼此独立的只读批次，中继核对原生调用身份、当轮工具声明、职责目录和路径权限。工具在执行前校验具体参数。参数不合要求时，宿主沿原调用编号返回失败回执，同批其余查询各自返回结果。GameSproutCodex 把这些回执带入同一回合的下一次请求。模型修正参数后发起新调用，已经完成的查询无需重放。

混有写入、构建、命令等操作的批次仍须在放行前逐项检查。不得假设一个查询失败会阻止其他操作执行。未获授权、路径越界、调用身份冲突或流不完整时，不得借参数纠正放行。工具失败回执和下发前拒绝分别验收，最终以原生回合终态及最终回复判断任务是否完成。

静态查阅的可用视图取自当轮宿主声明。[共享输入定义](../AgentApp/Modules/Shared/ReaViewInputs.def)只记录偏离单路径、无方法参数的例外。工具据此生成参数说明和校验规则，中继在混批或重新选择操作时使用同一份定义。增加输入形状不会授予新权限。

离线验收用 `Agent.Context.NativeArgumentRecovery` 检查失败回执、同批查询、修正调用和同轮最终回复，用 `Agent.Collaboration.DispatchDelivery` 检查工单交付与签收。核对 12 月 17 日和 18 日的两份原始记录时，另运行[历史回放入口](../AgentApp/Tests/CheckNativeArgumentRecovery.py)。前两个位置参数为同一配置的 `AgentAppTestHost` 和 `ZNativeMemoryIsolationView` 驱动，`--scratch` 指定仓库外的临时目录，`--success-rollout` 读取成功记录第 3 轮，`--failure-rollout` 读取失败记录第 1 轮。

历史对照把已配对的原始调用和回执交给隔离的 GameSproutCodex 线程，逐条核对持久化与模型输入，复核两轮原有终态，不执行历史命令。恢复验证另起隔离项目，从原提示重新发出两批目录查询。原记录没有保存被拒绝的调用，测试用重建的错误参数触发真实宿主回执，模拟模型收到该回执后才发送修正调用和最终答复。该检查只验证执行链路，不能据此评价线上模型的回答质量。

### 报告任务怎样使用多个工具

受保护的输出任务在收集资料时可以一次提交最多八个不同的只读查询。可用范围取自当轮已授权的工具，输出文件是否分段不改变这个范围。中继先检查完整回复，再将原始调用交给 GameSproutCodex。内核调度原生动态工具，宿主按调用编号逐条返回结果。文件发布和命令导出仍须各自单独提交。[文档限制](../AgentApp/Modules/Shared/DocumentLimits.def)供工具声明、宿主执行与中继共同读取。

当[整批检查](../AgentApp/Modules/ContextBudgetModule/tool_rejection.py)证明尚未放行且满足纠正条件时，受管中继在开流前返回 HTTP 422 和一次性标识。[内核请求循环](../codex_source/codex-rs/core/src/client.rs)限同一回合纠正一次。中继核销标识，复核菜单和预算，每次请求分别计费。未执行的调用不写成工具事件。流不完整、授权无效或无法核对调用身份时停止。验收以宿主保存的实际工具结果和发布文件为准。

工具未开放、选择了未注册的操作或目标越界时，整份提案都不下发。满足上述条件时，内核可在原授权菜单内重新选择或用文字说明限制。已回传的工具结果继续保留。中继在现有费用数据库的独立表中按请求记录回合、范围摘要、原因分类、调用数量、未执行事实及纠正决定。未注册名称只计数，不存参数、原始调用编号或模型返回的正文。拒绝记录和计费回执分别核对，模型请求有用量不代表工具已经执行。

[续作回放入口](../AgentApp/Tests/CheckNativeContinuation.py)使用同一构建的 `AgentAppTestHost` 和 `ZNativeMemoryIsolationView`，以 `--scratch` 指定测试目录，`--rollout` 只读提供原始历史。先核对历史终态、调用与回执的顺序，再将批次和分段位置用于离线模拟。没有保存在原始记录中的拒绝提案由测试构造。历史命令不会下发，模拟服务的答复不能用来判断线上模型的表现。

[界面回放入口](../AgentApp/Tests/CheckUiReplay.py)依次接收同一构建的测试宿主、`ZUiReplayView`、`AgentExecutionProtocolHost`、事件数量和截图目录。用 `--rollout` 传入同一份历史，测试在最后一段发布前停留，核对上一步的暂存回执、计时变化和左侧状态，放行后再核对最终答复及等待提示已消失。常规离线回归不依赖个人历史文件。

## 项目需求如何跨会话追踪

1. [项目规格](../AgentApp/Modules/Shared/ProjectSpecification.h)按项目保存正文、验收条件和计划。保存时检查预期修订，先归档旧修订，再原子替换当前版。[会话模块](../AgentApp/Modules/SessionModule/SessionModule.cpp)在用户提交新需求时读取修订，早于会话启动和调度排队。修订 0 表示立项时未设置规格，后续新增规格不改变该任务。任务引用的历史版本不可用时报告错误。
2. [会话任务记录](../AgentApp/Modules/CollaborationModule/SessionWork.cpp)使用工作键区分同一线程的多次开发。原生首回合绑定后保留其身份。后续工作替换活动位置时归档前一项。工单按可信来源和父子链分组，手动工单缺少来源时只关联其自身和后代。
3. [需求接口](../AgentApp/Modules/Interface/IProjectRequirements.h)是任务模块提供的宿主能力。项目变更通知使对应索引失效。分页和单条查询按立项修订展示历史进展、签收、独立验证和候选。确认记录绑定项目、需求和候选摘要。历史完成状态只描述当时的交付。
4. [继续原任务](../AgentApp/Modules/CodexAdapterModule/RequirementContext.cpp)沿用原会话和原生回合协议。界面只提交需求标识。会话模块核对活动工作，协议模块在执行前重新校验，模型收到有界的原请求、证据和立项规格。规格正文仅作为用户数据。
5. [独立复验](../AgentApp/Modules/CollaborationModule/Verification.cpp)根据同源实现交付检查已有验证工单，保留上一版交付和签收历史。最终集成校验在后台检查同一候选能否覆盖全部目标。独立测试必须由相应的验证工单出具。

### 工单交付与原始目标验收

一轮回复结束、工单签收和用户目标完成是三个独立事实。工作台按工单编号、修订和执行会话关联阻塞记录。即使用户后来发送了相同的文字，继续某张工单时也要核对原单和原执行方。

分段写入时，[工单上下文](../AgentApp/Modules/ContextBudgetModule/ticket_context.py)只向模型展示最近 16 份草稿。这个上限不影响较早草稿的有效期。[中继](../AgentApp/Modules/ContextBudgetModule/budget_guard.py)按当前工单、修订和路径核对最新原件及草稿编号。已被新版本替换或已消耗的编号不能再次使用。

Windows 上，[宿主](../AgentApp/Modules/Shared/TicketSource.h)和[中继](../AgentApp/Modules/ContextBudgetModule/execution_facts.py)按相同顺序查询机器级 Git 安装位置，使用绝对路径和共享的 [Git 枚举参数](../AgentApp/Modules/Shared/TicketSourceRules.def)。无法完整列出构建输入时，中继将构建有效性标为未知。

Windows 工单构建意外中断后，[工具模块](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp)重新核对原始回执、工作区和本次执行的租约。只有确认 Windows 启动进程和 WSL 进程树都已退出并完成租约清理，才可记录中断并允许新回合复验。原操作保留中断结果，不能重放或用作成功证据。

Windows 冷启动时，任务和运行记录目录各自达到 128 项后，[读取器](../AgentApp/Modules/Shared/AgentRecordLoader.h)分批读取原件，每批最多 16 项，同时最多 4 路。含超过 1 MiB 文件的批次顺序读取。主线程按目录枚举顺序核对身份和隔离异常，检查完所有运行记录后再补建确实缺失的记录。这样，即使最后一批的改名文件指向第一批的任务，也不会提前补写。

派单时可以用 `delivery_contract` 固定项目相对文件清单 `files` 和验证要求 `verification`。约定保存在工单内，接单方不能在交付时更改。验收以[交付约定](../AgentApp/Modules/Shared/DeliveryContract.h)、[构建清单](../AgentApp/Modules/Shared/TicketBuildEvidence.h)和[工单记录](../AgentApp/Modules/CollaborationModule/CollaborationModule.cpp)为准。

| 验证要求 | 机器可核实的条件 |
| --- | --- |
| `none` | 逐一核对约定文件、实际附件、快照字节和摘要。 |
| `build` | 还需有本修订实际成功执行的构建证据，核对调用身份、构建目标和候选输入。 |
| `test` | 还需满足受管测试的执行条件，普通构建成功不能替代测试。 |

这些约定不会扩大文件权限。未声明结构化约定的文字调研仍可提交报告。对于有原生来源的需求，即使没有立项规格，[需求投影](../AgentApp/Modules/AgentTaskModule/RequirementProjection.cpp)也会列出用户原始目标和生效工单的验收条件。项目需求窗口把实际选中的条目与候选标识一起交给宿主。宿主重新读取候选，核对全部条目，需要工作区证据时再复核源码。退回重交、证据变化或更换候选后需要重新确认。

构建或测试通过只证明指定目标在对应输入上执行过。指定应用能否启动、操作路径是否符合用户需求等结论仍须有该交付物本身的运行证据。只读回放可证明宿主正确识别受阻、拒绝误签，不能据此将原任务标为完成。

### 规格如何贯穿首派、续作和恢复

[协议适配器](../AgentApp/Modules/CodexAdapterModule/RequirementContext.cpp)在准入后复核项目、会话和线程，按冻结修订读取归档。已有直接任务、同源工单、依赖工单和原任务续作优先使用各自可信来源。模型不能指定宿主的修订参数。无原生来源的手工新建工单在创建时读取规格。

[原生回合绑定](../AgentApp/Modules/CodexAdapterModule/NativeSpecBinding.cpp)在提交前暂存原生队列标识和立项修订，按启动通知或请求响应确认。冷恢复时按同一线程的原生提交标识匹配唯一回合，缺失时保留待确认状态，冲突时停止。相同文本不能确认另一次提交。还原协调者的首派来源不授予额外的文件写入权限。缺少可信来源时禁止首派。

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

Windows 项目使用两种路径表示。[项目模块](../AgentApp/Modules/ProjectModule/ProjectModule.cpp)保留用户选择的盘符路径，用于工作区、会话和工具参数。`rootDriveIdentity` 记录该盘符实际对应的共享根。另一个卷上的附加目录和输出目录通过 `directoryDriveIdentities` 记录各自的绑定。`driveIdentityFor` 只查询卷身份，访问范围仍由会话、工单或输出授权决定。加载项目列表时只读本机配置，打开工作区时再校验。没有绑定记录的项目在宿主首次验证成功后保存身份，后台任务只核对授权时取得的身份。

[DriveBinding](../AgentApp/Modules/Shared/ProjectFileAccess.h)按卷根句柄建立映射。打开文件或目录后，只有位于该共享根内的句柄路径才能换回盘符路径。随后还要核对项目边界、职责子目录及文件目标。[会话目录](../AgentApp/Modules/Shared/SessionDirectories.h)、工单的真实工作区、交付快照的来源和验收时读取的项目源码共用此约定。私有工单账本、快照存储和应用运行组件继续使用自身的目录校验。

[工作区访问协调](../AgentApp/Modules/Shared/WorkspaceAccess.h)按规范化路径持有系统范围锁。协作账本、写入目标和交付快照各自保护所需范围，同目录的无关文件可并行处理。同一账户下使用该机制的宿主进程彼此协调。外部编辑器和其他机器仍需靠文件版本复核发现变化，发生冲突时重新读取和处理，宿主不自动合并内容。

[平台能力](../AgentApp/Modules/Shared/PlatformCapabilities.h)区分不启动进程的查询和实际隔离探测。启动程序存在仅说明具备探测入口。查询不会访问模型服务，隔离命令仍须在运行时校验工作目录、权限和工具链。

## 重启时如何核对执行位

[会话存储](../AgentApp/Modules/SessionModule/SessionDrafts.cpp)在 `sessions.json` 保留草稿、待认领的任务和准备记录。历史归属按会话、线程、回合在 `session-turns` 中逐条保存，按需读取。已恢复的原生回合必须与原提交、项目、会话和线程一致。若工单已落盘、会话确认尚未写完，恢复时重核同一条归属，禁止因历史索引缺失自动再发。

1. [调度模块](../AgentApp/Modules/ProjectExecutionModule/ProjectExecutionModule.cpp)在发送原生请求前保存执行位。重启时保留已有执行位，包括尚未收到回合号的提交。单独一条没有回合号的派发记录不能补造执行位，仍由会话核对原生回执。结果未明的工单不会自动重派。
2. [会话模块](../AgentApp/Modules/SessionModule/CollaborationDispatch.cpp)依据派发记录判断是否尚未发送。若在保存执行位后、更新提交标记前中断，允许打开原线程核对。即使临时线程已消失，旧执行位释放前也不能占用新位置。收到释放通知后重新读取工单状态，撤销或换版的工单不会沿用先前的准入决定。
3. [协议适配器](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp)按原生线程协调后台核对与前台恢复。前台打开时，已经发出的后台查询收尾后交接，前台重新读取快照、核对队列。断线使旧请求失效。历史查询未命中时还要区分内存中的活动线程与真正缺失的记录，已知回合须有对应终态才能据此释放。

会话丢失临时线程 ID 后，若执行记录仍待核对，打开会话会建立连接，保留草稿并核对旧线程。若同一提交号对应多个原生回合，保留待核对的需求绑定并告警。原生线程已确认空闲且回合均已结束时，释放执行位，让其他项目继续。

恢复持久线程前，[协议适配器](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp)先读取原生手动队列。缺失的线程可能在这一步就被拒绝。只有同一连接、同一次打开、同一线程的 `thread/turns/list` 和 `thread/read` 都确认缺失，才会发出带 `threadMissing` 的失败事件。两次只读核对共用原请求的剩余时间。历史缺失但线程仍在内存、服务断线、回包无效或身份不符时，都保留原绑定。

会话模块单独检查提交进度。已派发或无法确认是否提交的任务继续等待核对，原始错误文案不能授权重派。若未提交的工单受阻后已换临时线程，显式继续时还要检查替代线程本身。核对期间保持受阻，有历史时保留原会话和草稿。仅当替代线程也确认缺失且工单仍匹配时，才可为该工单重新打开线程。

原生队列已经返回待发输入时，即使恢复随后报错，也保留原输入，不再尝试按缺失线程替换。若执行队列已在提交前确认取消，派发记录保存 `admissionCancelled`。该工单仍然暂停，同会话的新工单可以正常核对迟到的临时线程。

用户在后台核对期间点击“更早”时，同一线程的翻页等核对结束后再发出。重开会话优先于等待中的翻页，断线、换线程或游标失效会取消旧请求。不同线程可以并行查询。

## 运行配置与测试隔离

正式宿主使用系统应用数据目录。默认模型、会话指定的模型、服务地址、密钥和预算只取自应用保存的现行配置与凭据。中继以隔离模式启动，通过私有标准输入接收配置。macOS 正式应用使用包内 Python，其他布局使用构建时确定的解释器路径。禁止通过环境变量补齐缺失配置。

Apple Silicon 的发布树和测试树分开构建。受管命令由随包的隔离启动器在一次性 Linux 客体内执行。核验步骤、依赖和适用范围见 [Mac 装配与验收](AgentApp在Mac上的装配与验收.md)。

每次启动 GameSproutCodex 时，适配器只检查一种配套布局。macOS 正式应用只使用包内的 `Contents/Resources/codex-runtime`，平铺构建使用宿主同级的 `codex-runtime`。两者之间不做回退。Release 在后台核对编入宿主的清单摘要、文件集合及各程序摘要。清单或程序变化时停止启动，重新部署经过验证的宿主与配套运行包。内核使用应用指定的独立 `CODEX_HOME`，检测到该目录的 `.env` 时拒绝启动并保留原文件。

仅测试构建生成 `AgentAppTestHost`，负责隔离数据、模拟程序及测试诊断。正式宿主拒绝 `--plugin-dir`，不能启用测试引导。发布使用独立的 `BUILD_TESTING=OFF` 构建目录，禁止混入测试宿主及测试插件。

排查启动故障时可为测试宿主单独设置 `AGENTAPP_STARTUP_TRACE=1`，捕获标准错误中的 `AgentApp startup` 行。默认关闭。每条记录带进程号、阶段、事件与自进入主函数起的单调耗时，插件以加载序号标识。相同阶段和插件的结束时间减去开始时间就是该阶段耗时。

[重启测试驱动](../AgentApp/Tests/CheckQueuedDispatchRecovery.py)在隔离用例目录保存每次启动的 `*.startup.json` 和阶段日志。先查看 `outcome`、`missing`、`first_failed` 和 `last_stage`。若 `driver_killed` 为真，`returncode` 是测试终止进程后的回收结果，判断进程是否自行退出要看终止前的 `exit_code`。没有阶段记录时无法据此断定具体模块卡死。

当 `outcome` 为 `fixture_error` 时，先检查模拟服务返回的异常类型、函数和行号。定制某一线程的历史回包时，只接管该线程的查询，其他线程继续读取各自的原生历史夹具。

## 并行离线验收

更新 GameSproutCodex 时，先按[配套运行包流程](../AgentApp/Tools/Codex/README.md)构建 AgentApp Release。`AgentAppCodexRelease` 在每次 Release 构建前检查运行包。构建、预编译包导入和 CTest 共用 [deploy.py](../AgentApp/Tools/Codex/deploy.py) 的校验逻辑。标准构建目录和自定义输出目录都从 CMake 取得当前配置与宿主路径。

Windows 下先确认 VS 打开的解决方案所在目录。构建、运行包安装、清单头文件和 CTest 清单均以这棵构建树为准。若从另一棵树调入正式包，必须显式指定完整包并在当前树完成校验、编译和测试。验收时核对两个宿主的目标架构、清单摘要和原生用例实际启动的程序路径。再次增量构建时检查运行包和头文件未被无故重写。

Release 离线验收通过 `Agent.Tests.ReleaseRuntime` 核对实际安装，`Agent.Tests.CodexDeployment` 模拟换版和误部署，`Agent.Execution.CodexExecutable` 检查内核定位，`Agent.Tests.HostIsolation` 检查两个宿主的边界。筛选原生测试时，CTest 会把随包检查加入执行计划。保留所有用例的通过、失败与未运行记录，并核对运行包清单。仅有相同的 Git 提交号不足以确认编译配置。

每轮测试保留回执、项目数据和日志，运行时插件单独清理。[CMake 宿主测试](../AgentApp/Tests/FixturePlugins.cmake)只部署所需动态库，同卷优先使用硬链接，无法链接时临时复制。宿主成功、失败或超时返回后，先移除本次部署的文件，再检查结果。[Python 宿主测试](../AgentApp/Tests/TestPluginFixture.py)在独立的临时目录中准备插件，多次启动宿主可复用这份目录，测试进程正常退出或抛出未捕获异常时清理。强制终止测试进程可能跳过清理。验收时检查运行目录是否残留动态库和调试符号，同时保留构建目录中的原始插件和测试驱动。

[CTest 资源配置](../AgentApp/Tests/TestResources.cmake)在同一次 CTest 运行中生效。真实隔离执行、REA 运行时、密集重启各有独立的资源锁，同组互斥，不同组仍能并行。大型编译、常规与官方 REA 分析、两万条回执读写各占用两个并行槽。资源锁不跨 CTest 进程，也不限制应用中的用户会话。

Windows [双命令回放](../AgentApp/Tests/CheckNativeCommandBatch.py)使用真实 GameSproutCodex 和离线响应。两次长命令首次等待各至少 10 秒。纠正时只提交一次空轮询，至少等待 5 秒。收到这次回执后，下一次正常请求才合并两个尾部轮询。普通和映射盘回放各自独占 CTest 执行槽。用例同时核对两个在运行的进程、两份独立租约、纠正次数、退出码、命令执行次数及清理结果。

启用 Windows 隔离测试后，`Agent.Tools.InterruptedBuild` 在 WSL 中启动实际构建，确认开始后强退独立测试宿主。复验覆盖租约仍占用、退出证明缺失、原回执变化、重启恢复及新调用重新验证。Windows 测试夹具读写和清理多层会话索引时使用扩展路径，传给 Qt、Git 和 WSL 的路径保持原生形式。

[临时线程恢复测试](../AgentApp/Tests/CheckProvisionalRecovery.py)在一个离屏宿主中打开十个独立项目，逐一核对原生请求、工单、会话草稿和提交记录。需要验证跨进程持久化的用例仍实际重启宿主。恢复夹具使用请求与回执作为同步点，不能用固定休眠判断派发完成。

输出上限、审查恢复和原生工具恢复都要密集启动进程，与其他重启矩阵共用 `agent_restart`。[原生工具恢复](../AgentApp/Tests/CheckNativeToolRecovery.py)保留每例独立的中继、app-server 和数据目录。案例开始、中继就绪、原生线程绑定、回合结束和进程退出时立即输出阶段、案例与全程耗时。超时后先核对最后一个阶段，再对照同一时段其他测试与整机负载，区分某一步停滞和多次冷启动累计变慢。

调度审计只核对 CTest 内部资源和实际并行度。若 Git、编译、协议回放等互相独立的操作同时变慢，保留原始失败，按时间对齐整机 CPU、CTest 和外部构建进程树的用量。短进程或脱离进程树的服务可能漏采。外部负载只作诊断依据，不能据此跳过用例或把失败改判为通过。

[界面负载回放](../AgentApp/Tests/UiReplayView.cpp)独占这一轮 CTest 的执行槽。切到 Agent 页并确认时间线、详情栏均可见后开始统计 10 毫秒心跳。报告中的 `p95_ms` 和 `max_ms` 包含事件涌入、核对、切会话和中断。宿主的 `update_us` 还包含此前的启动更新，不能直接据它判定回放心跳延迟。

[执行过程](../AgentApp/Views/SessionUI/TraceWorkspace.cpp)在每条命令下分区展示命令和结果。开始事件提供命令和工作目录，结束事件提供状态、可选的退出码和输出正文。实时输出复用 ApprovalModule 接收的原生增量，按会话、实际线程、轮次和调用编号匹配。回放停在命令开始时，不能提前显示完成后的结果。离屏测试在界面显示增量后才允许模拟服务继续发送，分别核对运行中和结束后的画面。

Windows 的 `Agent.Context.NativeStepRecovery` 使用配套内核、真实中继、本机模拟服务和不会解释命令的测试宿主，检查超窗后同轮继续、再次超窗、原进程及重启后继续、空摘要拒绝、混批纠正和越权拦截。核对命令实际执行次数、回执配对、压缩前后的原始问题与用量变化。中继不能证明合法的宿主专属操作混批时，整批拒绝且不发放纠正凭据。

日常回归使用合成数据。复核事故时可给[回放脚本](../AgentApp/Tests/CheckNativeStepRecovery.py)的 CTest 命令附加 `--main-rollout`、`--worker-rollout`、`--sessions` 和 `--usage` 四个本机文件参数。[证据提取](../AgentApp/Tests/StepRecoveryFacts.py)只读核对原生回合、任务身份、用量和窗口配置。未写入原生记录的完整请求估算取自事故现场。缺失的混批参数用已授权的终端和计划调用重建。模型响应和命令输出由本机模拟，禁止把历史命令交给解释器执行。

从主仓根目录对已构建的 Release 版本执行以下命令。日常调试可另设 `$config = "Debug"`。启用 `AGENTAPP_TEST_LINUX_ISOLATION` 才会注册完整隔离测试。每次验收使用新目录，测试清单和实际运行使用相同过滤条件。若任一用例失败，先保留原始输出和现场。

```powershell
$dir = "AgentApp/build"
$config = "Release"
$run = Join-Path $dir ("parallel-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $run | Out-Null
$jobs = 5
$env:QT_QPA_PLATFORM = "offscreen"
$env:AGENT_ASSIGN_LIVE = "0"
$offline = @("--test-dir", $dir, "-C", $config, "-LE", "live-qwen|local-qwen", "-E", "^Agent\.Desktop\.Live")
ctest @offline --show-only=json-v1 > "$run/plan.json"
if ($LASTEXITCODE) { throw "获取离线清单失败" }
$tests = (Get-Content -Raw "$run/plan.json" | ConvertFrom-Json).tests
if ($config -eq "Release") {
    foreach ($name in "Agent.Tests.ReleaseRuntime", "Agent.Tests.CodexDeployment", "Agent.Execution.CodexExecutable", "Agent.Tests.HostIsolation", "Agent.Execution.NativeHistoryContract", "Agent.Context.NativeToolRecovery") {
        if ($name -notin $tests.name) { throw "Release 验收缺少 $name" }
    }
    if ([System.Environment]::OSVersion.Platform -eq [System.PlatformID]::Win32NT) {
        foreach ($name in "Agent.Execution.NativeWindowsCommand", "Agent.Execution.NativeCommandBatch", "Agent.Context.NativeCommand", "Agent.Context.NativeStepRecovery") {
            if ($name -notin $tests.name) { throw "Windows Release 验收缺少 $name" }
        }
    }
}
ctest @offline --no-tests=error -j $jobs --output-on-failure --output-junit "$run/result.xml" *> "$run/run.log"
$lastLog = Join-Path $dir "Testing/Temporary/LastTest.log"
# JUnit 可能截断输出。下次执行前单独保留阶段记录。
if (Test-Path -LiteralPath $lastLog) {
    Select-String -LiteralPath $lastLog -Pattern '^NativeToolRecovery case=' |
        ForEach-Object { $_.Line } | Set-Content "$run/native-stages.log" -Encoding utf8
}
if ($LASTEXITCODE) { throw "请检查 $run/run.log 和 $run/result.xml" }
$suite = ([xml](Get-Content -Raw "$run/result.xml")).testsuite
if ([int]$suite.tests -ne $tests.Count -or [int]$suite.skipped -or [int]$suite.failures -or [int]$suite.errors) {
    throw "有用例未运行或未通过，请检查 $run/result.xml"
}
python -B AgentApp/Tests/CheckTestResources.py --plan "$run/plan.json" --log "$run/run.log" --jobs $jobs
if ($LASTEXITCODE) { throw "资源调度核对失败" }
```

排查工具超时时可为测试宿主单独设置 `AGENTAPP_TOOL_TRACE=1`。标准错误里用 `(pid, call)` 关联同一次调用，查看 `phase`、`event`、阶段时长 `elapsed_ms` 和剩余预算 `remaining_ms`。多个阶段可以共用同一个截止时间，不能把各阶段预算相加。工具追踪默认关闭，记录中不含命令、文件名或工具输出正文。

受管命令的 `command_run` 记录宿主等待监督进程的结果。若隔离环境内部先触发超时，宿主可能只收到非零退出码。还要核对工具回执和监督器诊断。取消测试等待本次子进程的标准输出，再核对同一次调用的取消、进程退出、租约释放及回执。

## 在 Windows 上验证真实映射盘

用 CMake 配置项 `AGENTAPP_TEST_MAPPED_PARENT` 显式指定一个当前账户可写的映射盘目录。该配置只用于测试注册，留空时常规离线用例不依赖网络盘。测试使用独立的随机子目录，退出时核对目录身份并清理。测试宿主、会话配置、插件和原生运行组件均保留在本机。下面假定 `$dir` 指向已配置的本机构建树，并已在 Z 盘准备好专用空目录。

```powershell
cmake -S AgentApp -B $dir "-DAGENTAPP_TEST_MAPPED_PARENT:STRING=Z:/AgentAppTests"
if ($LASTEXITCODE) { throw "映射盘测试配置失败" }
try {
    cmake --build $dir --config Release --parallel 5
    if ($LASTEXITCODE) { throw "构建失败" }
    ctest --test-dir $dir -C Release -L mapped-project --no-tests=error --output-on-failure
    if ($LASTEXITCODE) { throw "映射盘测试失败" }
} finally {
    cmake -S AgentApp -B $dir "-DAGENTAPP_TEST_MAPPED_PARENT:STRING="
    if ($LASTEXITCODE) { throw "未能清除映射盘测试配置" }
}
```

[项目创建与会话夹具](../AgentApp/Tests/MappedProjectFixture.py)覆盖离屏创建、修改和恢复。[工单协议回放](../AgentApp/Tests/CheckMappedRoot.py)从只有盘符路径的项目开始，核对文件实际内容、交付快照、签收和重启后的记录。改挂场景只替换测试配置中的预期共享身份，禁止更改系统的盘符映射。[原生线程测试](../AgentApp/Tests/CheckNativeMappedRoot.py)使用随包 GameSproutCodex 和本机回环接口，验证两次启动读取到不同的文件内容。

## 离线验证入口

| 要核对的行为 | 测试或夹具 |
|---|---|
| 资源分配与实际并行时间线 | `Agent.Tests.ResourcePolicy`、[执行日志校验](../AgentApp/Tests/CheckTestResources.py) |
| 随应用部署的 GameSproutCodex 与历史、队列夹具的行为对照 | `Agent.Execution.NativeHistoryContract` |
| 临时线程确实缺失、仍在运行或无法确认时的提交与草稿保留 | `Agent.Execution.ProvisionalRecovery`、`Agent.Collaboration.QueuedDispatchRecovery` |
| 未加载线程、空页、进程早退和超时 | `Agent.Execution.RecoveryFixture` |
| 提交号冲突、跨项目执行位释放、单会话断线后保留草稿 | `Agent.Execution.DetachedSpecConflict` |
| 后台核对时请求更早页、断线取消与回调次数 | `Agent.Execution.RecoveryPaging` |
| 前台打开与后台历史查询交错、旧执行位和派单恢复 | `Agent.Execution.RecoveryInterleaving`、`Agent.Collaboration.AdmissionCrash`、`Agent.Collaboration.QueuedDispatchRecovery`、`Agent.Execution.MissingRolloutRecovery` |
| 部分线程创建失败、同一实例复用与实际任务停机 | [Foundation 独立测试](../Foundation/Tests/SafeThreadChecks/CMakeLists.txt)中的 `SafeThreadStartup`、`TaskCompletionBudget` |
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

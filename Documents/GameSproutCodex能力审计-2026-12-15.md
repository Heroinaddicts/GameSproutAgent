# GameSproutCodex 与 AgentApp 能力审计

2026-12-15 · Windows ARM64 · 面向 AgentApp 技术决策

## 结论

**继续使用 GameSproutCodex 作为模型执行内核，由 AgentApp 对项目权限、任务、费用和最终结果负责。现阶段不引入第二套工作流引擎、知识库服务或向量数据库。** 这个判断适用于当前工作区。我们没有做外部产品性能排名，也没有验证模型在真实项目上的自主修复率。

复用收益最大的是 Codex 已有的工具错误回传、线程恢复、技能加载和历史压缩。眼下有三处具体阻碍。

1. **普通会话可能在模型拿到错误之前结束。** 同一个虚构工具，直连随包 Codex 时模型第二次请求能收到失败回执。经当前 AgentApp 中继后，第一条请求便终止。修复入口在工具拒绝如何回传。
2. **直接开启共享记忆会让两类请求归错地方。** 隔离实验中，目录 A 的历史经目录 B 的模型路由提交提炼，随后整理记忆的新线程因没有预算绑定收到 409。默认配置下没有发现已生成的记忆。该实验没有发送真实项目数据。
3. **现有“已验证”只验证过调用格式。** 在工具真正完成前，模型换用另一个合法工具就可能使旧错误计数变成已验证。新增的通用经验原型没有进入运行链，还会接收相互矛盾的证据。不能让它直接影响下一次执行。

优先顺序是先把可恢复的错误回传给模型，统一任务级证据和费用边界，再在隔离环境中接入记忆。所有决策都应同时覆盖无子会话的直接任务和协作工单。

## 1. 审计范围与证据口径

| 对象 | 本次核对结果 |
|---|---|
| 主仓 | `52810a95122acbe3d4292262f38bb1edb6b527dd` 加审计开始前已有的 53 个工作区条目。以下“当前源码”包含未提交文件 |
| 子模块 | `codex_source` 固定在 `5b55a09b1879f3de00fff022cb08565960571bd9`，`Foundation` 为 `47eeb131599b9a8a67359284a901fb75fef994d3` |
| 分叉边界 | 与已合入的 OpenAI 基线 `405de5bd73` 比较，31 个文件有差异，增加 503 行、删除 37 行。涉及用户目录、原型和维护等。本文分析的原生记忆、技能与执行循环来自当前子模块 |
| 实际二进制 | Debug 的 `deploy.py --verify` 通过，随包 `codex.exe` SHA-256 为 `218A05A220F5FDB12D426D6B2EE020D6B1CF9990B68FCF87C8FE97EA364002D2`。本机 Release 输出缺 `codex-runtime`，未验证 Release |
| 本机配置 | 默认 AgentApp 配置目录中只查环境覆盖是否存在、功能键、目录有无和只读数据库聚合。未取真实会话正文做实验。记录含两个 CLI 版本，不能用历史记录证明某次启动使用哪个二进制 |
| 验证边界 | 随包原生 app-server、工作区 Python 中继、本机回环模拟 Responses、现有 Debug 测试程序。未重编 Qt 应用，未启动模型，未向 DeepSeek 发请求。没有用模拟成功代替真实模型效果 |

[可执行文件选择](../AgentApp/Modules/CodexAdapterModule/CodexExecutable.h#L17) 依次考虑显式覆盖和应用旁的部署。整个部署目录不存在时仍可能回落到系统 CLI。目录存在却不完整时会停止。首次诊断应记录实际路径、构建版本与线程配置，避免把不同二进制的结果混用。

## 2. 十项能力对照

| 范围 | GameSproutCodex 已有 | AgentApp 当前接法 | 技术决定 |
|---|---|---|---|
| 1 记忆 | 从旧线程提炼摘要、整理索引、注入后续上下文，可选记忆工具 | 主开关原生默认关闭。使用共享应用目录，模型与预算按线程匹配 | 先隔离再启用。摘要只作候选线索 |
| 2 Skills | 发现本地技能、显式选取、提供技能目录与使用指引 | 关闭系统内置技能。项目技能仍可发现，显式引用能装载正文 | 复用发现和加载。宿主保留必须遵守的执行条件 |
| 3 多代理协作 | 父子线程、代理状态、通信与等待 | 固定项目会话、跨目录工单、临时读测委派、串并行队列 | 保留一个派单方。原生父子图不代替工单修订与验收 |
| 4 工具错误恢复 | 非致命调用错误可回传给同一线程继续推理 | 中继提前拒绝，部分普通任务直接结束。隔离工单另有受限的纠正请求 | 统一回传可恢复拒绝，权限与执行校验继续生效 |
| 5 上下文 | 历史压缩、跨窗口恢复、完整线程历史 | 原生阈值、请求投影、精确计数或估算、输出预留并存 | 保留原生压缩，统一有效预算，不自建第二个摘要器 |
| 6 计划与目标 | 单轮计划事件、持久线程目标、自动续跑能力 | 当前配置关闭目标与计划工具，宿主有任务状态及排队 | 优先显示计划进度。未经预算与调度接管，不启自动续跑 |
| 7 持久化与恢复 | 线程、对话历史、压缩检查点、读取与恢复 | 宿主保留运行记录、工具回执、派单与版本、产物和审批 | 保留两种记录，用共同身份对账，禁止按对话重放副作用 |
| 8 模型路由与重试 | 自定义 Responses 提供方、传输重试、用量通知 | 会话选模型，中继控制路由、费用、重试和上下文预算 | 保留统一计费。纠正、压缩、审批和记忆必须计入归属任务 |
| 9 重复建设 | 模型循环、上下文和技能管理已具备 | 宿主另有工作流状态、协议纠正、经验存储原型 | 复用内核与真实工作流证据。避免再建代理循环及多份经验真相 |
| 10 实际冲突 | 原生使用线程生命周期与共享记忆目录 | 宿主依据项目、角色、工具菜单、费用额度授权 | 优先修复回执中断、跨目录提炼、内部线程 409、审批零计量和假验证 |

### 当前调用顺序

1. [适配层启动](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1160) 设置应用级 `CODEX_HOME` 和自定义 Responses 模型服务，再按会话解析模型与目录。
2. [线程配置](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1423) 通过 `thread/start` 或 `thread/resume` 交给 Codex。原生内核组织对话、历史、技能、工具调用及后续请求。
3. [中继入口](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L3064) 验证线程归属、选择模型、构造本轮允许的工具，裁减上下文、预留额度并检查模型回复。
4. 只有放行的调用才进入工具执行。宿主产生[真实工具记录](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp#L163)，[工作流观察器](../AgentApp/Modules/CollaborationModule/Workflow.cpp#L74)消费适用的回执。回复合规、执行成功、目标达成分别发生在不同时间。

## 3. 工具为什么会中断

### 对照实验

使用临时 `CODEX_HOME`、只读测试目录和 1M 合成模型配置。模拟服务先返回合法结构的 `function_call`，名称为未注册的 `audit_unknown`，调用标识为 `call_x`。若收到下一条请求，模拟服务才返回 `done`。

| 路径 | 模拟模型收到的请求 | 第二次请求中的证据 | 最终状态 |
|---|---:|---|---|
| 随包 Codex 直连模拟服务 | 2 | `function_call_output` 含 `unsupported call: audit_unknown` | completed |
| 随包 Codex 经当前中继，组件会话 | 1 | 无后续请求，返回 `tool_unavailable` | failed |
| 随包 Codex 经当前中继，无子会话的项目主会话 | 1 | 无后续请求，返回 `tool_unavailable` | failed |

这里证明的是通道差异。模拟服务按脚本返回第二次结果，只能证明 Codex 允许模型看到拒绝并继续，不证明真实模型一定能自行修复。实验没有接项目 MCP 执行器，不能据此断言某张历史截图的唯一根因。

- [Codex 非致命错误分支](../codex_source/codex-rs/core/src/stream_events_utils.rs#L474) 可将失败变成有调用标识的工具结果，并请求跟进。致命错误仍然终止。
- [普通轮中继](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L3578) 对未开放工具执行[流失败或 HTTP 400](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L3041)。它刻意不追加隐藏的第二次付费生成。工单部分阶段最多有一次纠正机会，检查点、重复失败等分支还会提前停止。
- [工具菜单](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L1368) 按角色、阶段、授权重新收窄。只切原生配置开关可能导致提示、实际工具和校验结果不一致。

**建议只在一个边界处理工具决策。** 宿主在执行前给出当前可用工具、参数约束和拒绝依据。仅对于已完整解析、有唯一调用标识、能证明确未执行且有合法替代动作的请求，将拒绝作为本次调用的失败回执，交给原线程继续。需要在原生分发前或宿主工具入口接住拒绝，不能把未经授权的模型调用放过中继，也不能凭空向历史塞一个没有配对调用的输出。

调用执行过但结果未知时先对账。涉及真实写入的请求必须先核对调用标识、目标版本与产物。权限不足、预算耗尽、支付失败、半截调用、用户停止不自动重放。原生跟进和宿主重试共同扣减同一个任务额度，禁止两层分别重试。无新信息、无可区分的实验或无剩余额度时停止，展示已完成内容和阻塞依据。

## 4. 记忆与 Skills 实际接入程度

### 原生记忆

[功能表](../codex_source/codex-rs/features/src/lib.rs#L1664) 中 `features.memories` 默认关闭。[线程默认配置](../codex_source/codex-rs/config/src/types.rs#L400) 的生成与使用偏好、数据库行上的 `memory_mode`、专用记忆工具开关各有独立含义。新配置无旧目录且没有显式覆盖时，[解析器可选用 V2](../codex_source/codex-rs/core/src/config/mod.rs#L3973)。

本机默认应用目录中可见 6 条 `gamesprout` 线程记录，5 条来自 `0.174.0-alpha.17`，1 条来自 `0.177.1`，均标为 `enabled`。配置未显式设置记忆主开关，未发现记忆产物目录，`memories_1.sqlite` 里 `stage1_outputs` 与 `jobs` 均为 0。只能说明检查范围内没有已生成经验的证据。

[触发入口](../codex_source/codex-rs/app-server/src/request_processors/turn_processor.rs#L864) 在有输入的新回合启动后运行。[异步管线](../codex_source/codex-rs/memories/write/src/start.rs#L32) 排除临时及原生非根代理，依赖状态库。[历史挑选](../codex_source/codex-rs/state/src/runtime/memories.rs#L231) 排除当前线程，但不按项目、目录或模型提供方过滤。[默认门槛](../codex_source/codex-rs/config/src/types.rs#L60) 是最近 10 天内、闲置至少 6 小时，每次至多提取 2 条。它不负责刚刚失败的那一次现场处置。

**跨目录提炼实验。** 在两个独立临时环境分别执行直连与经中继测试。每组内部只有一个共享应用目录，先在工作目录 A 生成带唯一标记的合成历史，关闭进程后仅将临时库中的该线程时间设为 7 小时前。切换到工作目录 B，显式开启 V2，返回[合法的两字段提炼结果](../codex_source/codex-rs/memories/write/src/phase1_output.rs#L26)。在回环代理上观察请求的标记、线程身份与状态。

| B 启动后的请求 | 直连本机模拟服务 | 经 AgentApp 中继 |
|---|---|---|
| B 的正常任务 | 200，含 B，不含 A | 200，含 B，不含 A |
| 第一阶段提炼 A | 200，使用 B 的线程标识与原生提炼模型名 | 200，仍含 A，模型名改为 B 绑定的模型，写入 1 条阶段结果 |
| 第二阶段整理 | 新线程请求抵达模拟服务，HTTP 200 | 新线程被拒，HTTP 409，提示推理线程没有唯一的 Agent 预算绑定，未到模拟服务 |

直连模拟服务没有执行真实文件整理，两个对照组均未产出通过校验的最终摘要。直连组 200 只代表可抵达。被观察到的跨目录内容在**后台记忆提炼请求**中，B 的正常提问里没有 A 标记。整个实验没有使用用户的项目或付费模型。

[原生记忆运行时](../codex_source/codex-rs/memories/write/src/runtime.rs#L330) 在提炼时使用启动方的调用上下文，[整理阶段另起线程](../codex_source/codex-rs/memories/write/src/runtime.rs#L416)。宿主按线程绑定模型并[重写请求模型](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L3148)。**不应为了解决 409 放开无绑定线程。** 先按项目和允许的数据去向分隔历史、索引和摘要，再让后台任务声明来源、父任务、模型路由、独立额度和取消信号。来源不清则不提炼。

**读路径独立验证。** 在临时 `memories_v2/memory_summary.md` 预置唯一测试标记。默认配置下 `thread/memory/read` 和模型输入均没有标记。显式开启记忆后，两条通道都带标记。另开 `memories.dedicated_tools` 时，直连请求有 `memories` 工具命名空间，经当前普通会话中继后该命名空间消失，摘要仍在。说明摘要注入与按需查询是两条独立路径。[原生注入](../codex_source/codex-rs/ext/memories/src/extension.rs#L49) · [摘要读取](../codex_source/codex-rs/app-server/src/request_processors/thread_memory.rs#L12) · [实验接口](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs#L777)

V2 的[整理指引](../codex_source/codex-rs/memories/write/templates/memories/consolidation_v2.md#L1)与[产物校验](../codex_source/codex-rs/memories/write/src/workspace.rs#L113)关注摘要和索引。校验检查版本行、四个标题和字节上限。[本地检索](../codex_source/codex-rs/ext/memories/src/local/search.rs#L288)包含归一化文本的子串匹配。这些能力适合提供线索，不能据此确认两个失败同因，也没有验证某项操作是否真的解决问题。

### 技能

[技能发现](../codex_source/codex-rs/ext/skills/src/host_service.rs#L292) 区分系统、用户和项目来源。`skills.bundled.enabled=false` 仅关闭内置部分。临时项目放入 `.agents/skills/audit-synthetic/SKILL.md`，分别给技能名称、描述、正文放不同标记。

| 检查 | 普通请求 | 显式引用 `$audit-synthetic` |
|---|---|---|
| `skills/list` 发现项目技能 | 是 | 是 |
| 模型输入出现技能名 | 是 | 是 |
| 描述和正文标记进入模型输入 | 否 | 是 |
| 出现 `How to use skills` 指引 | 否 | 否 |

样本采用测试夹具的大窗口模型目录。当前[构建模型目录](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L192)并未显式开启技能使用说明，原生[指引拼装](../codex_source/codex-rs/ext/skills/src/fragments.rs#L25)受模型字段控制。不能承诺随便一句自然语言就会读取正确技能。当前应用模块未发现主动管理 `skills/list`、`skills/extraRoots/set` 和 `skills/config/write` 的接入。

建议复用原生发现、选取和注入，项目只暴露获准的技能。对必须通过的权限、验证、发布条件，由宿主统一判定。用户无需为普通开发请求手写技能名。只有经过独立样本验证、范围稳定且无敏感内容的重复方法才值得沉淀为技能建议，禁止从单次错误自动生成可执行脚本或扩大权限。

## 5. 任务、计划和恢复的职责

| 能力 | 当前实现与边界 | 接入选择 |
|---|---|---|
| 会话与派单 | [临时委派](../AgentApp/Modules/CodexAdapterModule/ChildAgents.cpp#L9)使用独立线程、限制读测目录、去重和让出父执行位。[跨会话工单](../AgentApp/Modules/SessionModule/CollaborationDispatch.cpp#L833)有修订、交付、验收、手停和受限恢复。原生[代理图](../codex_source/codex-rs/agent-graph-store/src/store.rs#L24)记录父子边与状态 | AgentApp 继续控制项目派单。只把有父来源和存储记录的原生代理连到视图，不假定所有独立线程都在原生图中 |
| 原生多代理 | 当前设置 `agents.enabled=false`。原生 [v2 和旧开关](../codex_source/codex-rs/features/src/lib.rs#L1876)有独立语义，[最终选项](../codex_source/codex-rs/core/src/config/mod.rs#L1889)还要看覆盖 | 不同时开两套派单器。按实际发给模型的工具、原生事件和执行记录确认能力 |
| 计划与长期目标 | [update_plan](../codex_source/codex-rs/core/src/tools/handlers/plan.rs#L85)产生进度事件。[目标运行时](../codex_source/codex-rs/ext/goal/src/runtime.rs#L516)可以在活动线程空闲时继续下一轮。目标按[线程持久化](../codex_source/codex-rs/state/goals_migrations/0001_thread_goals.sql#L1) | 计划可先只读展示。开启工具前检查最终工具菜单和 `turn/plan/updated` 订阅。目标自动续跑须先对接队列、停止与额度 |
| 直接任务 | [宿主选择流程](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1936)允许无子会话的主会话进入直接流程。[结束验收](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L2268)能在模型返回后改判失败 | 直接任务与工单复用 `ObserveWorkflow`。普通和探索模式可跳过强验证，不能笼统声称所有任务都经过构建验收 |
| 持久化 | [原生读取](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1359)、[项目执行状态](../AgentApp/Modules/ProjectExecutionModule/ProjectExecutionModule.cpp#L138)和[临时运行状态](../AgentApp/Modules/AgentRunModule/AgentRunModule.cpp#L67)各自有用 | 恢复前核对进行中轮次、工具记录、产物和工单版本。明确未执行才可补发。未知状态标为待核查 |
| 检查点与回滚 | [工单检查点](../AgentApp/Modules/ToolRunModule/TicketFileTools.cpp#L523)是业务下一步决策。原生[压缩检查点](../codex_source/codex-rs/history/src/compaction_checkpoint.rs#L1)用于历史恢复。[thread/revert](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread.rs#L1403)只改变历史 | 保留工单修订和工作区证据。会话回退不能作为撤销已写文件的证明 |

[热恢复逻辑](../codex_source/codex-rs/app-server/src/request_processors/thread_processor.rs#L5027)在已有活动或订阅时可能忽略配置覆盖。跨轮次更改模型、技能或记忆需分别验证冷启动、热重连和在途任务，不能只检查配置界面。

## 6. 上下文、模型与费用

### 压缩存在，预算仍可能错位

[适配层](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1435)设置模型目录与自动压缩阈值，尊重更早的显式阈值。当前自定义提供方的常规路径可进入[原生摘要](../codex_source/codex-rs/core/src/session/turn.rs#L2057)，[本地整理逻辑](../codex_source/codex-rs/core/src/compact.rs#L316)仍会请求配置的模型。若接线上模型，压缩同样可能产生费用。宿主[上下文投影](../AgentApp/Modules/ContextBudgetModule/context_projection.py#L317)只裁减特定请求，排除非普通轮次等场景，不能替代持久摘要。

使用 [CheckNativeContextOverflow.py](../AgentApp/Tests/CheckNativeContextOverflow.py) 驱动 Debug 随包 Codex，模拟服务返回合成计数。四项都通过。

| 离线场景 | 观测 |
|---|---|
| 1M 启动及恢复 | 配置 1,048,576，原生报告可用 996,147，自动压缩阈值 943,718 |
| 128K 历史以 8K 重新打开 | 输入项由 11 递减至 5，6 次本机拒绝，2 次模型转发，摘要和最终回答完成 |
| 缩到最小仍不合适 | 9 次本机拒绝，0 次模型转发，明确返回 `contextWindowExceeded`，无自动重试 |
| 当前单条就超限 | 1 次本机拒绝，0 次模型转发，明确停止 |

计费累计输入会重复包含不同请求中的相同历史。单次可见上下文、累计用量、一次生成的输出上限是三项不同约束。在 1M 窗口内单次输出达到 16,384 仍可能截断，压缩历史不能直接解决。工具参数不完整时不能执行残片，发布进度必须来自真实分段回执。

[中继的输入上限](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L3416)为有效窗口减输出预留再减 8。以 [默认预留](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L2450) 为例，128K 减 16K 后可用 114,680，比原生 90% 的 117,964 更早触顶。1M 同样预留可用 1,032,184，情况不同。

**项目子会话和临时代理要区分。** 前者可独立选择模型。临时读测代理[继承父模型](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1329)，还有[单独的 8K–64K 预算](../AgentApp/Modules/CodexAdapterModule/Delegation.cpp#L10)。8K 档预留 2,048 后只剩 6,136。模型端仍可能按大窗口触发摘要。这是源码可推导的边界，尚未证明是任何一轮历史故障的原因。

建议按角色统一有效输入预算，扣除预留、工具和本轮增量，在确有必要时使用原生 [thread/compact/start](../codex_source/codex-rs/app-server-protocol/src/protocol/common.rs#L813) 并观察压缩完成事件。对已超限的新输入单独提示，禁止无效重复摘要。

### 远端自动审批与金额上限

[远端自动目标](../AgentApp/Modules/ContextBudgetModule/ContextBudgetModule.cpp#L344) 及[审批绑定](../AgentApp/Modules/ContextBudgetModule/ContextBudgetModule.cpp#L444)可给审批线程 `target=0`。中继只有主会话和组件会话在该值时跟随模型。其余角色在[默认窗口分支](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L3402)传入计数量 0，[费用预留](../AgentApp/Modules/ContextBudgetModule/task_usage.py#L110)在设置金额上限时拒绝无法估价的请求。

用 [DeepSeek 模拟夹具](../AgentApp/Tests/DeepSeekFineCountTests.py#L105) 绑定合法的父线程、审批线程与逻辑模型 `deepseek-flash`，只允许两个本机端口。结果如下。

| 审批目标 | 合成任务上限 | 预检输入 | HTTP | 模拟上游请求 |
|---|---:|---:|---:|---:|
| 自动 0 | 不限 | 0 | 200 | 1 |
| 自动 0 | 1,500 分 | 0 | 400 | 0 |
| 32,768 | 1,500 分 | 1,109 | 200 | 1 |

1,500 分是测试参数，未发生消费。第三行用于证明计量分支不同，不建议写死审批窗口。正确方向是所有需要估价的请求进入同一计量过程，保持无法估价时停止的约束，不以关闭费用上限换取通过。传输重试已由[启动参数](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1187)限制，仍须核算跨层生成、续跑和独立后台任务。

## 7. 从未知错误到可复用经验

### 现状与缺口

- 当前工作区中，[纠正策略](../AgentApp/Modules/ContextBudgetModule/recovery_policy.py#L7) 和[短期计数](../AgentApp/Modules/ContextBudgetModule/recovery_memory.py#L9)均限定 8 个错误码，按项目、模型、阶段、权限和工具名等计算作用域。它们已列入 [Qt 资源](../AgentApp/Modules/ContextBudgetModule/budget.qrc#L1)，精确处理少量已知协议问题。
- [confirm](../AgentApp/Modules/ContextBudgetModule/recovery_policy.py#L95) 由[模型回复验证通过后](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L4002)调用。`tool_unavailable` 对任一合法函数调用即可匹配，`write_mode` 看是否选了 `create_file`。它不能证明工具成功，更不能证明文件已经按要求发布。
- [证据原型](../AgentApp/Modules/ContextBudgetModule/tool_evidence.py#L62)优先散列错误码，否则归一化文本再散列。文字不同容易漏配，同一公共错误码也会混入不同原因。[经验存储原型](../AgentApp/Modules/ContextBudgetModule/verified_lessons.py#L87)能存取候选记录。这两份文件未接入当前中继和资源清单，不属于已运行功能。
- 已有的[工作流验证](../AgentApp/Modules/Shared/WorkflowRules.h#L177)更接近业务需要。构建失败后可记录比较、假设、实验，在相同目标的新候选版本上重新构建。复验仍失败会保留实验，达到限制可升级。应从这里取结果证据，不能把构建通过推及文档、审批或交互效果。

### 如何判断两个不同报错是否同因

建议将经验写成一条可被证伪的判断。保留适用范围、预期状态、观测差异、候选解释、排除条件、最小实验、修复前后结果和证据引用。报错文本或向量相似度只负责找候选。

1. **还原现场。** 先区分模型请求未发送、回复未放行、工具已执行、结果待确认。关联项目、权限、运行版本、任务、线程、轮次、调用标识、工单修订、目标版本和已发生的副作用。记录脱敏摘要和证据引用，避免保存原始提示、密钥与大段源码。
2. **提炼假设。** 优先利用已有回执与配置差异。允许原线程根据未见过的信号提出多个原因与区分试验。它必须写出“若原因成立应观测到什么”和“什么证据会推翻它”。宿主确定哪些试验可执行。没有证据时保持未知。
3. **匹配候选。** 先按项目、允许的数据去向、权限、工具契约与版本排除不适用记录，再用目标、失败阶段、状态差异、既有试验和语义检索候选。只有候选的前提可在当前现场验证，且没有反证时，才采用它的下一步检查。文本一致不能直接触发修改。
4. **做最小对照。** 优先只读检查、离线回放或一次可逆实验。固定任务与目标，尽量只改变一项条件。旧条件失败，新条件通过，且原始目标的验收通过，才能把修复和故障联系起来。多个条件一起改变或网络自行恢复时只记观察，避免错误归因。
5. **验证用户要的结果。** 工具名合法、工具返回成功、真实结果满足请求分开记录。构建看同一目标和新版本的真实测试。文档看发布回执及文件内容。交互式页面还需实际点击并确认对应内容变化。可复用各工具已有的验收能力，无需为每句报错增加规则。
6. **谨慎升级与撤回。** 第一次成功只保留有证据的项目内候选。独立场景复验通过后，下一次才建议提前检查或使用低风险处置。出现反例、版本变化、验收失效时降级或撤销。历史经验不能授予新权限或覆盖当前用户指令。

**用本次实验说明。** “无法估算费用”和“审批发不出去”可能都来自审批请求跳过计量。只有确认审批身份、默认目标、金额约束、预检输入为 0、上游没有收到请求，并通过计量对照，才支持这个判断。反过来，相同的 HTTP 400 还可能来自未开放工具。若已有模型输出且拦截发生在回复校验阶段，审批计量假设就被否定。两者不能共用修复动作。

**宿主自身的缺陷需要另一种处理。** 模型拿不到回执、路由绑定错误、审批缺失计量时，模型无法自行改变授权实现。AgentApp 应保存可复现的最小样本，阻止重复扣费，交由维护流程修复，经回归后再关闭。不能靠写入记忆掩盖产品缺陷。

## 8. 实施顺序与验收标准

以下均为建议，尚未修改产品。

| 顺序 | 责任范围 | 交付与通过条件 |
|---|---|---|
| P0，先恢复错误回传 | 原生适配、中继、工具执行 | 保留一处本轮工具与权限判定。对照测试中，未开放工具执行次数始终为 0，安全拒绝可回到原线程，真实执行至多一次。主会话、组件、工单都覆盖。失败、取消和预算耗尽不追加隐式付费重试 |
| P0，先保证经验可信 | 执行记录、工作流、测试 | 合法工具调用只记为协议通过。负向回执、陈旧修订、错误目标、重复回放和未验收输出不得升级为经验。先让两组失败的实验测试通过，再检验重启与撤销 |
| P0，原生记忆启用前置条件 | 配置隔离、模型路由、预算 | 不对现有共享目录全局启用。将 A、B 目录改成两个项目及不同模型路由，双向测试。A 的内容不能进入 B 的请求。提炼、整理、读取全部有归属、额度和停止能力，未绑定线程仍拒绝 |
| P1，统一计量与上下文 | 模型、预算、代理调度 | 默认审批在有额度时能计量并通过，无额度时请求数为 0。覆盖 8K、128K、1M、冷热恢复、单次截断、临时代理、压缩及费用归属 |
| P1，按需引入技能和计划 | 原生适配、界面 | 对比技能发现、注入、实际使用、结果验收四个阶段。用户只描述目标。计划显示不触发新任务，停止后不自动续跑 |
| P2，评估检索技术 | 验证与数据 | 用留出的同因异文、同文异因、新错误和过期经验样本，对比结构化筛选、原生摘要与检索、再加语义检索。比较误用、漏召回、复发、首次解决、额外请求与耗时。只有现有候选召回确实不足，才引入额外索引 |

### 哪些工作可以省下

- 继续使用当前 Codex app-server，不重写模型对话循环、线程恢复、技能加载或基础压缩。暂不接入 LangGraph 一类外部编排框架。若以后出现现有调度与工单无法表达的跨服务持久流程，再根据真实缺口评估。
- 先用已有任务与执行记录关联证据，原生摘要提供检索线索。向量索引和 Wiki 可以帮助查找或阅读，不能判定修复是否生效。缺少可衡量的召回问题时，增加服务只会扩大同步和隔离范围。
- 保留确定性的权限、参数、审批、预算和产物校验。待替代流程通过离线回放后，再合并重复的错误枚举和计数，将 `verified` 限定为相应证据级别。不要把每个错误码重写成一套完整的业务流程。
- 优先通过现有 app-server 协议和宿主边界接入。如原生没有表达“调用未执行且可纠正”的必要接口，再考虑对子模块做小范围、独立可回归的修改，降低后续同步成本。

## 9. 离线验证清单

| 项目 | 结果 | 限制 |
|---|---|---|
| Debug 部署一致性 | 通过 | Release 未找到随包运行时 |
| 随包 Codex 的原生压缩测试 | 4 个场景通过 | 合成计数，不代表真实模型的压缩质量 |
| 选定 Debug CTest | 18/18 通过，85.31 秒 | 既有构建，非完整测试集，未重新编译。包含工作流、工单恢复、模型计量、路由和协作 |
| Python 独立测试 | `RecoveryRelay` 9/9、`RecoveryMemory` 9/9、`RecoveryPolicy` 6/6、`ContextProjection` 13/13、`TaskUsage` 15/15、`VerifiedLessons` 9/9 | 部分与 CTest 重叠，不能累加成独立覆盖数 |
| [ToolEvidenceTests](../AgentApp/Tests/ToolEvidenceTests.py#L102) | 7 个方法中 1 个失败 | 拆分同一方法的断言后，重复 JSON 字段能拒绝，但 `isError=true`、`success=false`、回执名不同、更新修订已存在、执行人不同都仍可能得到证明记录 |
| [UnknownRecoveryRelayTests](../AgentApp/Tests/UnknownRecoveryRelayTests.py#L109) | 4 个方法，2 个方法涉及失败，合计 5 条失败记录，含子用例 | 未观察到预期诊断。失败发生在诊断断言，不能据此宣称后续经验升级与防复发已验证 |
| 补充对照 | 未开放工具、技能标记、共享历史提炼、金额上限审批、证据冲突 | 使用临时夹具和内存观察点，不含线上请求，未新增产品或测试实现 |

### 如何复核

以下命令在仓库根目录的新 PowerShell 会话中运行，依赖已构建的 ARM64 Debug 及 Qt。运行前应先确认部署校验成功。测试选择排除在线模型标签，桌面测试使用离屏模式。最后两组实验测试在本次快照预期有失败，单独检查各自结果。

```powershell
python -B AgentApp/Tools/Codex/deploy.py --app AgentApp/build/arm64/bin/Debug/AgentApp.exe --verify
if ($LASTEXITCODE -ne 0) { throw '运行时未通过校验' }
$originalCodex = $env:AGENTAPP_CODEX_EXE
try {
    $env:AGENTAPP_CODEX_EXE = (Resolve-Path 'AgentApp/build/arm64/bin/Debug/codex-runtime/codex.exe').Path
    python -B AgentApp/Tests/CheckNativeContextOverflow.py
} finally {
    $env:AGENTAPP_CODEX_EXE = $originalCodex
}
$env:QT_QPA_PLATFORM = 'offscreen'
$env:QT_FORCE_STDERR_LOGGING = '1'
$env:WSL_UTF8 = '1'
$env:PYTHONDONTWRITEBYTECODE = '1'
$env:PATH = 'C:\Qt\6.12.1\msvc2022_arm64\bin;' + $env:PATH
ctest --test-dir AgentApp/build/arm64 -C Debug -LE 'local-qwen|live-qwen' --no-tests=error -j 2 --timeout 155 -R '^Agent\.(Workflow\.(TaskIntent|Direct|debug|spec)|Collaboration\.(OutputLimitRecovery|PaymentRecovery|ReviewRecovery|CoordinatorOutput)|Context\.(RecoveredRead|TicketWorkState|AgentBudgets|BudgetRelay|RecoveryRelay|DeepSeekFineCount\..*|SessionModelRelay)|Execution\.OutputRouting)$'
Push-Location AgentApp
try {
    foreach ($name in 'RecoveryRelay','RecoveryMemory','RecoveryPolicy','ContextProjection','TaskUsage','VerifiedLessons','ToolEvidence','UnknownRecoveryRelay') {
        python -B "Tests/${name}Tests.py"
        Write-Output "$name exit $LASTEXITCODE"
    }
} finally {
    Pop-Location
}
```

补充实验沿用 [native 与 Responses 夹具](../AgentApp/Tests/CheckNativeContextOverflow.py#L74)、[临时中继策略](../AgentApp/Tests/OptionalRemoteCountTests.py#L134) 和[隔离的计费夹具](../AgentApp/Tests/DeepSeekFineCountTests.py#L105)。用当前解释器内的测试包装暴露原生 RPC、切换临时配置、观察 HTTP 状态和合成标记。第 3、4、6 节记录了变量和预期观测。以上已有测试命令不会自动重建这些额外对照，建议在正式开发时先将它们固化为回归测试。

**本次交付仅为审计报告。** 未改动产品、测试和子模块源码，没有开启真实记忆、进行线上重试或提交 Git。

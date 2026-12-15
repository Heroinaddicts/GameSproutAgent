# 以 GameSproutCodex 为核心的 AgentApp 重构分析

2026-12-15 · 主仓分析基线 `7d20257` · GameSproutCodex `5b55a09b18` → `321c5794e6` · OpenAI 主线 `405de5bd73` → [f03392deb3](https://github.com/openai/codex/commit/f03392deb3fbe16306b951378896e81e5c55b6e4)

## 主程决定

**同一项机制只保留一个执行主体。GameSproutCodex 已提供的能力由内核运行，AgentApp 通过协议使用，禁止另建等价实现。** 业务团队需要区分三件事。内核知道哪次调用发生了，宿主知道它属于哪张工单，用户需要知道当前交付是否满足需求。三个问题共享一条执行身份。

优先通过 App Server 使用内核。内核已有实现但协议缺字段时，先在 GameSproutCodex 分支提供最薄的协议扩展和契约测试。若原生能力只有实验入口或业务语义尚有差异，明确暂留代码、缺口和退出条件。避免增加并行运行的第二套实现。每次上游同步后重新核对这些差异。

当前分析不要求改写 Foundation、替换 Qt、增设插件或迁移业务数据库。本文给出重构顺序和退出条件，产品行为尚未改变。

## 一、这次同步改变了什么

上游新增 103 个提交，涉及 844 个文件。四个共同修改文件为 Cargo.lock、核心配置、seatbelt 和 TUI 快捷键。自动合并无文本冲突。双向比较忽略行号和上下文后的补丁，31 个定制文件的增删内容与合并前一致，上游增删也完整保留。

| 上游变化 | 对 AgentApp 的实质影响 | 接入判断 |
|---|---|---|
| [归档中断恢复](https://github.com/openai/codex/pull/68009)、[Windows SQLite 增量回收](https://github.com/openai/codex/pull/67795)、[回合摘要](https://github.com/openai/codex/pull/67995) | 原生历史继续演进。委派摘要只覆盖指定信封，项目工单事件不能只靠摘要核对 | 优先迁移通用历史读取。底层维护交给内核 |
| [跨回合 MCP 目录复用](https://github.com/openai/codex/pull/68098)、[启动故障重试](https://github.com/openai/codex/pull/67948) | 可复用工具定义并刷新运行绑定。后续回合可重试 HTTP 连接初始化，不能据此重做曾执行的工具 | 使用原生发现、连接和调度。每次真正执行仍需核对当前业务许可 |
| [环境信息](https://github.com/openai/codex/pull/68048)、[技能说明](https://github.com/openai/codex/pull/68032)、[MCP 资源工具](https://github.com/openai/codex/pull/67955)按模型延后加载 | 可减少常驻提示开销。资源工具、技能工具和所有业务工具是不同集合 | 由模型能力元数据驱动，先验证自定义模型的工具可发现性 |
| [隔离的动态工具](https://github.com/openai/codex/pull/67973)、[宿主指令隔离](https://github.com/openai/codex/pull/67966) | 适合只看指定材料、无需保留历史的一次性审阅 | 实验能力。不能直接用于长期职责会话 |
| [命令重试审批](https://github.com/openai/codex/pull/67933)、[同回合 HTTP 连接池](https://github.com/openai/codex/pull/68026) | 同一执行项可能再次申请审批。连接复用只覆盖对应传输段 | 保留独立审批身份，连接复用不等于减少模型请求或计费 |

分页、线程恢复、原生压缩和多数工具事件在这次合并之前已经存在。同步源码不能自动启用宿主没有调用的接口。

## 二、所有权与删除清单

| 机制 | 内核负责 | AgentApp 只保留 | 应撤掉或禁止新增 |
|---|---|---|---|
| 线程、回合与流式事件 | 创建、恢复、中断、结果、调用 ID | 项目及角色到线程的映射、工单绑定、界面展示 | 从模型文本或时间戳猜测执行状态、第二套推理循环 |
| 普通历史与搜索 | 原生回合、条目分页、查询和原生持久化 | 业务扩展事件、已发布文件卡片、验收证据关联 | 常规恢复全量双读、通用历史镜像、新历史 SQLite |
| 工具发现与并发 | MCP 目录、协议调度、完成事件 | 工具定义、操作权限、工作区互斥、落盘结果 | 自行重建工具目录、重复启动恢复、用串行规则限制所有只读查询 |
| 工作区与审批 | 可表达的原生命令权限、审批请求与决定 | 项目职责目录、只测试授权、输出位置、临时产物、候选版本 | 宿主再实现一套通用终端。未证明等价前保留受管执行入口 |
| 对话上下文 | 历史、压缩、模型目录、环境和技能发现 | 工单必需证据、分段交付进度、模型适配、计费前检查 | 另做摘要模型、通用压缩器或第二套技能扫描 |
| 错误恢复 | 执行回执送回原生线程、协议重连 | 确认是否已执行、额外费用资格、业务结果核对 | 按报错文案枚举修复方案、两个层次同时自动重试 |
| 短期子代理 | 可复用且能表达宿主约束的启动、等待、结束 | 固定角色、项目并发、预算归属、跨会话工单 | 同一子任务同时由原生和宿主各派一次 |
| 目标与验收 | 线程目标、计划和进度 | 需求修订、交付、独立验证、签收与用户确认 | 用目标完成或模型自述代替真实测试结果 |
| 记忆与经验 | 原生候选摘要和检索 | 项目隔离、证据验证、适用范围、反例失效及费用 | 第二套通用记忆系统、未验证经验直接影响执行 |
| 用量与模型服务 | 原生请求、响应、用量和模型能力解析 | 本地与远程路由、价格及额度、未结算预留、专用计数 | 按相同请求重复入账、多层独立重试 |

## 三、优先拆掉哪几处重复实现

### 1. 会话恢复与回放

[适配器](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1594) 先收到 `thread.turns`，再调用 `ReadRolloutHistory`，部分情况下还用 `collaborationReceiptTurn` 再扫原始日志。[运行历史](../AgentApp/Modules/AgentRunModule/AgentHistoryStore.cpp#L142) 在启动发现未完结项时也会递归找文件。[构建脚本](../AgentApp/Modules/CodexAdapterModule/CMakeLists.txt#L8) 直接编译了另一插件内部的 RolloutHistory.cpp。

建议按以下顺序收回内核职责。

1. 分离“能否继续执行”和“显示多少历史”。[当前恢复逻辑](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1427) 用回合数组核对执行中状态、绑定和权限。不能把未加载、空数组当成已空闲。也要保留用户最后的有效输出目标及文件卡片。
2. 对具备分页能力的线程使用 [thread/resume 的 excludeTurns](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread.rs#L485)。先请求 `thread/turns/list` 最近一页，展开回合再取 `thread/items/list`，按返回游标继续。摘要默认逆序，展示与对账按真实执行顺序合并。在线事件按身份去重。实验性首屏和按 ID 读取只是优化项。
3. [新版摘要规则](../codex_source/codex-rs/app-server-protocol/src/protocol/turn_items_view.rs#L47) 不包含自定义的 `gamesprout_collaboration_event`。[原生完整项](../codex_source/codex-rs/core/src/hook_runtime.rs#L855) 已有保存具名外部输出路径。用完整项验证来源、事件内容摘要、唯一回合与中断重启。找不到或匹配多次时保留受阻并要求对账，不能据此重发。通过对照后删除专门的文件扫描。
4. 用真实恢复和回放测试证明展示与证据等价，再删除常规 JSONL 解析和跨插件编译。原生压缩卷格式由内核处理。业务历史只保留原生条目没有的任务、项目、签收、费用和发布信息。迁移不自动清理用户原件。

### 2. 工具记录、工单查询与证据

对当前配置目录做过只读元数据统计。6 个分页线程，123 个原生回合，2,598 个 MCP 项。2,313 个项目回执文件名都能用原生线程、回合和调用编号按 [宿主算法](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp#L25) 匹配。还有 285 个原生 MCP 项未对应这些文件，不判定为丢失。匹配只说明身份可定位。未读取正文比对内容，也未证明跨版本一致。

- **定位和身份。** 原生 MCP 项将 [call_id 映射为 item ID](../codex_source/codex-rs/app-server-protocol/src/protocol/thread_history.rs#L937)。按会话、线程、回合、调用项定位。宿主已给构建回执计算 [完整执行身份](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L676)，[普通工作流](../AgentApp/Modules/CollaborationModule/Workflow.cpp#L93) 仍会仅按 callId 提前返回。统一执行身份后，同一回合重复通知仅计一次，跨回合重号的失败必须使相应旧成功失效。业务附加工单号、修订和候选版本。
- **原件。** [原生持久化策略](../codex_source/codex-rs/rollout/src/policy.rs#L300) 可能省略超大参数、截断工具结果。保留宿主的 [工单修订、工作区、导入版本、发布状态](../AgentApp/Modules/ToolRunModule/ToolRunModule.cpp#L156) 和构建输入清单。不可用模型可见的摘要签收。
- **查询。** [C++ 已按项目、收件人、来源和分组建索引](../AgentApp/Modules/CollaborationModule/CollaborationModule.cpp#L151)。[中继](../AgentApp/Modules/ContextBudgetModule/ticket_context.py#L596) 却在执行单请求中先扫会话工具目录，再过滤工单。部分[同源查询](../AgentApp/Modules/ContextBudgetModule/ticket_context.py#L901) 还会扫整个工单目录。由宿主按工作区、工单修订给出有版本的最小回执引用和同源清单，中继仅取匹配内容。调度列表不含已签收项，不能直接充当完整清单。清单失效时重新核对，不能把缺失当成功。
- **性能。** 回放分页减少界面与宿主的数据量，不保证模型输入减少。分别记录首屏时间、磁盘访问数、内存、模型请求数及服务回报输入。原生历史索引已有增量事务，见 [thread_history.rs](../codex_source/codex-rs/thread-store/src/local/thread_history.rs#L123)。不直接写其私有表，也不另建通用历史库。

### 3. 模型、上下文与费用

[当前模型目录](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L137) 从 Qwen 元数据生成自定义模型条目。[默认配置](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L1255) 关闭工具搜索、内置技能、原生子代理及目标等能力。新版可通过 [模型元数据](../codex_source/codex-rs/protocol/src/openai_models.rs#L469) 表达技能与环境延后策略。应优先查真实模型能力，仅对原生缺少元数据的自定义供应商补齐经过验证的字段。模型窗口、输出上限、压缩阈值、技能暴露分别测试，禁止从窗口大小推断工具能力。

通用历史压缩使用原生机制。中继仅保留付费前必需的模型适配、计量、任务证据和交付投影。以同一任务离线对照原生压缩、宿主投影及二者组合，检查工具回执配对、跨段输出、重启、缓存与费用。只有证明同等效果后才删减 [历史裁剪](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L2457)。原生 [rollout 预算](../codex_source/codex-rs/core/src/rollout_budget.rs#L103) 不覆盖 [发前额度预留和异常结算](../AgentApp/Modules/ContextBudgetModule/task_usage.py#L88)。只允许一个层级为新增收费请求持有重试资格。

### 4. 协作、授权与异常恢复

**工作流与授权分离。** “运行已有测试，禁止修改代码”同时表明验证目标和源码限制。[意图识别](../AgentApp/Modules/Shared/TaskIntent.h#L74) 目前把它归入 Verify，后续 [standard 的检查](../AgentApp/Modules/Shared/WorkflowRules.h#L269) 与 [直接会话建单逻辑](../AgentApp/Modules/CollaborationModule/SessionWork.cpp#L237) 都可能丢失限制。宿主只确定用户授予的业务范围和角色限制，映射到内核现有权限与工具契约。宿主提供的工具在执行时核对工单、实际目录和版本。不能只隐藏工具或只下发提示。测试临时文件与源码写入分开，继续、重启、派生任务只能沿用或收窄许可。

**异常恢复。** 内核负责可执行工具的原生回执。对调用前已被中继拒绝的选择，仍需要一个明确的“未执行”结果。[当前回执](../AgentApp/Modules/ContextBudgetModule/tool_rejection.py#L16) 依赖 [unsupported call 文案](../codex_source/codex-rs/core/src/tools/registry.rs#L1397)。先检查原生是否提供同样的拒绝语义，缺失时在分叉补充有类型的结果，迁移后删除文案比较。待消费回执可过期，已消耗的纠正资格应绑定执行回合和任务额度，不能随 [1,800 秒缓存](../AgentApp/Modules/ContextBudgetModule/budget_guard.py#L799) 一起消失。状态不明时先查回执，禁止自动重做写入。

**审批身份。** [命令重试的协议说明](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/item.rs#L1709) 明确首次审批可能没有 approvalId，原执行项重试仍保留 itemId 并携带新的 approvalId。[现有适配器](../AgentApp/Modules/CodexAdapterModule/NativeTerminal.cpp#L48) 已区分审批身份。升级回归应覆盖同一执行项首次批准、第二次拒绝、过时响应到达，确认不会把原批准沿用到新申请。

**临时 Agent 与正式协作。** [原生多代理](../codex_source/codex-rs/core/src/tools/handlers/multi_agents_v2.rs#L26) 提供模型工具。先证明宿主能绑定角色、预算、取消和父任务让位，再替换 [临时启动与等待](../AgentApp/Modules/CodexAdapterModule/ChildAgents.cpp#L94)。原生线程队列有[冷恢复自动提交行为](../codex_source/codex-rs/app-server/tests/suite/v2/thread_queue.rs#L516)。不要同时用它和宿主提交同一输入。项目级串并行、冻结规格、空闲资格和跨会话验收仍由宿主决策。单主会话允许直接开发，有职责会话时主会话协调和验收，界面与派单入口共用接收资格。

**一次性审阅。** [isolatedDynamicTools](../codex_source/codex-rs/app-server/README.md#L403) 要求临时线程、空环境、独立函数和显式指令，禁止恢复。现有 [宿主请求处理](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L2225) 未接通这种动态调用。试点需先处理 `item/tool/call`，核对服务端回显，再发送审阅材料。不能通过这种审阅代替同一候选版本的构建与独立测试。

**记忆。** 当前不同项目和模型共享内核目录。以往[离线审计](GameSproutCodex能力审计-2026-12-15.md) 观察到跨目录路由和预算归属问题。启用原生记忆前，必须在两个项目、两种模型与独立额度下证实归属、反例失效和费用可追踪。保留[当前关闭配置](../AgentApp/Modules/CodexAdapterModule/CodexAdapterModule.cpp#L977)，不要另写通用知识库。

## 四、分批重构与验收

| 顺序 | 主责与配合 | 可验证的完成条件 |
|---|---|---|
| 0 新内核集成基线 | 协议适配、独立验证 | 由锁定源码在隔离位置构建 Windows ARM64 五个配套程序，核验清单。在同版宿主和模拟服务下比较旧版与新版，不改用户运行目录 |
| 1 先修授权和身份 | 工具与工作区、协议适配、项目会话与工单 | 主会话、协作、临时、重启与继续均可运行已有测试且不改源码。相同调用重复通知、跨回合重号、先成功后失败及反向顺序均正确 |
| 2 收回历史与查询 | 协议适配、执行与调度、Qt 工作台 | 首屏按页读取。普通回放无全卷扫描。压缩历史、跨页重复、已签收仍在输出、重连、文档卡片和自主停止不丢失。核对不清时不重发 |
| 3 中继与模型减负 | 上下文与模型服务、工具与工作区 | 活跃工单只取本修订证据。同源已签收单不漏、无关项目不混入。用 1,000、16,384、20,000 条历史加单一超长任务对照目录枚举数和读取数 |
| 4 逐项移交宿主重复功能 | 执行与调度、协议适配、独立验证 | 按能力分别试验临时代理、任务队列、技能和审阅。审查模型差异，冷恢复不产生额外付费请求，审批绑定独立，原生目标不替代签收 |

主程对每一项迁移核对原生接口、实际启用条件、业务差异、对照结果和待删代码。对照期间只比较只读结果，始终只允许一个执行方提交工具、派发任务或产生费用。新路径通过后移除重复实现和依赖，不留双写常态。后续上游更新优先重新运行协议与恢复用例。

## 五、本次验证边界

- 通过双亲、合并树、两侧逐行增删对比和 Git 差异检查。Foundation 保持 `fcea320`。
- Windows ARM64、Rust 1.99.1、锁定依赖离线运行。新版用户目录 5 项、项目配置隔离 1 项均通过。新版 `codex-app-server-protocol` 库测试 376 项通过，0 失败，1 项按上游定义跳过，属于[手动生成协议文件](../codex_source/codex-rs/app-server-protocol/src/schema_fixtures_tests.rs#L125)。
- 当前 AgentApp ARM64 Debug 离线基线 20 项通过，涵盖传输、恢复、审批、回放、预算、纠正、批次、上下文、记忆隔离与集成验收。用例分别使用现有配套程序、本机 CLI 或协议模拟，另有纯逻辑测试，不计为新版联调。
- Debug、Release 配套清单仍指向 `5b55a09b18`。本次没有重建整套 CLI 并部署，也没有证明新版与宿主的端到端运行效果。未启动本地模型，未发送收费请求。此报告是分析交付物，尚未实施表中重构。

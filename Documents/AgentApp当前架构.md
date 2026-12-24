# AgentApp 当前架构

AgentApp 提供项目导航、模型设置、原生会话界面和 REA 只读预览入口。配套的 GameSproutCodex App Server 负责代理运行。工作台如何使用见[原生开发流程](AgentApp原生开发流程.md)，开发职责见[开发组分工](AgentApp开发组分工.md)。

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
    Native --> MCP["REA MCP · 分析与指南"]
    MCP -->|rea_inspect| REA["独立 REA 执行服务"]
    UI -->|本地预览| REA
    Native --> Skills["工程技能与原生命令"]
    REA --> Capacity["系统共享的 REA 资源限额"]
    Skills -->|使用 REA 时| Capacity
```

1. 桌面端选定项目根、模型及权限。协议层只启动受控位置的配套内核，经标准输入输出进行初始化。
2. 创建线程调用 `thread/start` 并传入原生项目 ID。恢复线程使用 `thread/resume`，核对线程身份、项目、服务、模型、沙箱和审批策略。计划模式、权限和同服务的模型变更使用 `thread/settings/update`。权限确认依据实际设置或回读，缺少某一条通知时不据此推断成败。恢复时只允许主动请求收窄已加载线程的权限，核对失败禁止发送。
3. 普通发送统一调用 `thread/queue/add`，传入 `threadId`、`clientUserMessageId` 和包含文本及所选技能的 `input`。空闲时由内核启动，忙碌时由内核排队。工作台通过 `thread/queue/list` 查询、`thread/queue/delete` 撤回。中断后若队首仍在等待，用户可点击「启动待发」，以当前线程和队首 ID 调用 `thread/queue/start`，其余项继续由内核消费。
4. 审批保留原请求 ID。文件审批按线程、回合和条目核对具体变更。停止调用 `turn/interrupt` 时固定操作对应的线程和回合，两者发生变化时不会改停后继回合。断线后读取内核记录，不自动重发可能已经送达的操作。初始化仅退订未使用的 `turn/diff/updated`，文件变更和审批事件仍由工作台处理。

### 立即引导和待发项转引导

已排队的消息可以通过 `thread/queue/update` 编辑正文，或通过 `thread/queue/reorder` 调整同一线程的完整顺序。[会话层](../AgentApp/Modules/SessionModule/SessionInput.cpp)按下操作时固定线程、原生待发 ID 和完整条目指纹。编辑和排序还核对整队指纹，转引导另核对活动回合。启动、撤回、编辑、排序及转引导前均重新分页读取队列，检查权限和目标，检测到变化就取消本次操作。指纹包含原生元数据、附件和技能，不发送给内核。只编辑能够完整保留输入结构的消息。内核没有内容修订条件，外部客户端同时更改队列时仍有竞态，最终顺序以原生队列回读为准。

[会话输入](../AgentApp/Modules/SessionModule/SessionInput.cpp)提供两个引导入口。工作台在确认操作时核对项目、线程、活动回合、服务和权限。两者都以 `threadId`、`expectedTurnId`、`clientUserMessageId` 和原生 `input` 向 `turn/steer` 提交一次。输入可带技能字段，回合中途不会新加载选中技能的说明。

- 输入区「立即引导」调用 `SteerNow`，为本次草稿分配独立用户消息 ID，直接补充给活动根会话。它不依赖待发项，也不修改队列。
- 待发区「引导」调用 `SteerQueued`，重新读取队列并核对选中项 ID、消息身份、正文和技能。仅在 `thread/queue/delete` 确认已移除且原回合仍有效时，才用原输入和消息身份提交。原生删除无法同时检查内容版本。`thread/queue/start` 只在空闲时启动新回合，不能完成上述转换。详见[原生队列转引导评估](AgentApp原生队列转引导评估.md)。

在普通入队、直接引导或撤回待发项转引导前，会话层把原输入、消息身份及适用的目标回合写入[输入恢复记录](../AgentApp/Modules/SessionModule/SteerRecovery.cpp)，写入失败停止操作。`submission` 标记普通发送，`direct` 标记直接引导，`unknown` 和 `withdrawn` 分别标记撤回未确认和已确认。记录只用于核实与取回。普通入队响应、队列通知和原生用户消息可能乱序，按线程、消息 ID、正文与技能核对。队列项可在读取前已被消费，队列为空不能证明消息丢失。受理也不代表任务已完成。

每个线程独立使用 `input-recovery-<线程 ID 的 UTF-8 SHA256 小写十六进制>.json`。核实根会话后再加载，核对线程、原生项目、目录及映射身份。无法读取、记录损坏或归属不符时保留原件，保护对应会话的发送、归档和删除，不向其他项目显示原输入。其他会话不共用这份记录。用户可核对历史和待发队列，明确确认后隔离损坏或归属不符的原件。会话层重新核对当前视图、队列、文件和项目身份，在应用私有目录内保留独立的 `quarantine-input-<随机 ID>.json`。文件无法安全核对时保持原状。隔离不提交消息，也不恢复原件中的输入。

`turn/steer` 返回目标回合号只确认已受理。`steerConfirming` 表示仍待核对原生用户消息。按原线程、回合、`userMessage.clientId`、正文和技能核对，支持消息先于受理回执到达。重连时重新读取原生历史，涉及撤回时再核对队列。恢复记录不驱动派发，不会把消息转交其他回合或清除新草稿。

配套技能校验后通过 `skills/extraRoots/set` 交给内核。普通刷新用 `skills/list` 复用缓存。技能管理按当前项目返回的实际路径调用 `skills/config/write`，核对 `effectiveEnabled` 并强制刷新。技能变更通知和显式刷新也会重新加载。输入只采用启用项，当前项目的分项错误只显示数量。显式选择的技能以名称与路径随原生输入传递。内核在新回合开始时加载技能正文。两种引导遇到带技能的输入均需确认。立即引导默认「保留草稿」，待发项转引导默认「保持排队」。

### 实现边界

| 组件 | 负责内容 |
|---|---|
| [Launcher](../AgentApp/Launcher) | 初始化 Foundation 和 Qt，校验插件接口及 ABI，装载模块与主视图。独立的 AgentAppTestHost 供离线验证使用。 |
| [ProjectModule](../AgentApp/Modules/ProjectModule) | 读取和更新原生项目，核对工作区路径，保存界面选择、管理模型设置并同步公开服务目录。 |
| [CodexAdapterModule](../AgentApp/Modules/CodexAdapterModule) | 受控运行包、连接握手、请求与回复配对、事件转发、模型配置和专业工具注册。 |
| [SessionModule](../AgentApp/Modules/SessionModule) | 保存界面选择，读取原生线程及历史，展示原生父子关系、当前回合和待回复请求。 |
| [ToolRunModule](../AgentApp/Modules/ToolRunModule) | 连接独立 REA 服务，核实项目授权，转交本地预览请求和取消操作。 |
| [AgentReaService](../AgentApp/Tools/REA/Service) | 按授权接收分析请求，复核项目和输入快照，分配资源并返回允许展示的字段。 |
| [SessionUI](../AgentApp/Views/SessionUI) | 中文工作台、项目及会话树、对话、技能、审批、模型设置、手动 REA 预览。 |

### 项目与会话归属

[项目模块](../AgentApp/Modules/ProjectModule/ProjectModule.cpp)使用 `project/list`、`project/create`、`project/import`、`project/update` 和 `project/delete`。本机 `project-selection.json` 只保存选中项。工作台支持单根本地项目。删除项目解除原生归属，保留磁盘文件和线程历史。重新添加时使用新的幂等键，依原生状态核对同目录下未分配的持久根线程，保留归档状态。内核导入接口不支持以“仍未分配”为原子条件，避免多个客户端同时改动归属。

Windows 映射盘的同一个盘符可能指向不同共享目录。删除项目会移除原来的映射身份，重新添加时只创建项目，避免按盘符自动关联旧历史。

项目目录失效时保留移除登记的入口，仍须核对原生项目身份和会话状态。收到 `thread/project/updated` 时，转入当前项目的会话触发原生列表刷新，转出的会话从当前树移除。归属变化不删除历史。

### 原生线程与子代理

[内核注册表](../codex_source/codex-rs/core/src/agent/registry.rs)将根线程自身登记为 `/root`。工作台用会话行表示这个执行者。实际委派后，依据 [Thread](../codex_source/codex-rs/app-server-protocol/src/protocol/v2/thread_data.rs) 的 `parentThreadId` 挂接 Agent，支持多级委派。共享 `sessionId` 只能说明同属一个会话树。V2 委派线程遵守[原生直接输入限制](../codex_source/codex-rs/app-server/src/request_processors/thread_input.rs)。

[线程列表](../AgentApp/Modules/SessionModule/SessionHistory.cpp)先查项目，随后使用原生 `thread/list` 的 `ancestorThreadId` 分页查后代。普通列表会过滤无预览的记录，不能据此认定没有委派。工作台按线程、回合和条目标识显示并行操作、计划、公开进展和待处理请求。右栏随所选线程切换，思考摘要只取 `reasoning.summary` 和 `item/reasoning/summaryTextDelta`。选择节点只改变所查看的线程，不另建执行者。

[会话操作](../AgentApp/Modules/SessionModule/ThreadActions.cpp)使用 `thread/name/set` 和 `thread/delete`。删除和归档前独立分页核对根与后代，包含未加载的持久线程。对可持有待发项的线程用[只读队列核验](../AgentApp/Modules/Shared/NativeQueueCheck.h)查询 `thread/queue/list`。一条记录或仍有下一页就足以阻止整组操作，无需为查询而恢复会话。有在途操作、待审批、身份变化或无法确认队列为空时停止。原生删除按根处理整棵派生树，客户端在确认删除后清理选择。

[会话模块](../AgentApp/Modules/SessionModule/SessionModule.cpp)按 `Thread.projectId` 和 `modelProvider` 识别归属。`thread-preferences.json` 保存选择、权限偏好和需要按 ID 核实的已命名空会话提示。完全访问只在明确选择且内核确认后记入原线程的 `fullAccess` 绑定摘要，核对项目、根目录及文件系统标识、线程、服务和模型。恢复时以 Codex 原生接受的沙箱和审批策略为准。界面分别显示核对中、未确认和已生效的权限。历史内容从原生线程读取，按条目身份合并。用 `activeFlags` 分别标出待审批和等待用户输入，提问是否阻塞取原始 `isBlocking`。自动审核、严格审核和认证恢复按线程与活动回合投影，自动审核还按审核 ID 区分。只发布状态，不显示这些通知中的服务正文。

离开空闲根会话后，[会话层](../AgentApp/Modules/SessionModule/ThreadRelease.cpp)用 `thread/loaded/list` 核对已加载线程。仅在原生归属及空闲状态已核实、普通及归档后代都为空、没有活动目标、待答请求、未决输入、后台终端和待发项时，才调用 `thread/unsubscribe`。退订只针对本连接，其他客户端仍可能保持加载。重新选中时先等在途退订返回，再核实身份并恢复订阅。内核的 `thread/closed` 通知会清除当前连接的活动状态。

### 目标与恢复

[会话目标](../AgentApp/Modules/SessionModule/SessionGoals.cpp)以所选项目根线程的 `thread/goal/get` 和 `thread/goal/updated`、`thread/goal/cleared` 通知为准。未核实与已确认无目标分别处理，迟到的响应不覆盖新通知。用户通过 `thread/goal/set` 或 `thread/goal/clear` 修改目标，显式标注 `origin=user`。`tokenBudget` 只约束当前目标，省略表示保持，传 `null` 表示清除上限。目标状态、累计用量与当前回合状态分开显示。

冷打开前先核对目标和原生队列。无法核实时只读历史。没有已核实的当前订阅且存在活动目标或待发项时，默认先浏览历史，不调用 `thread/resume`。用户确认「恢复会话…」后再次核对目标、队列和加载状态。恢复可触发内核继续目标或消费队列，客户端不补发输入。

无活动目标的完全访问会话带待发项冷启动时，只有核实中断凭据才可自动恢复。工作台仅在本机发起停止、收到同一活动回合的中断终态且原授权有效时保存 `stoppedTurns`。恢复前检查根线程尚未加载、原授权仍匹配、队列未变，且原生最近回合的 ID、`interrupted` 状态和完成时间均可核实。新回合开始或授权变化会清除对应凭据。详见[队列恢复限制](AgentApp原生队列转引导评估.md)。

单独暂停目标保留正在运行的回合。「停止」固定原线程和回合，如有活动目标先请求暂停，再对仍在运行的原回合请求中断。暂停未确认时仍尝试中断，分别核对两项结果。中断不会撤回待发项，`thread/queue/start` 只用于启动核对过的队首。

### 历史与运行控制

[历史读取](../AgentApp/Modules/SessionModule/SessionHistory.cpp)在恢复时用 `initialTurnsPage` 请求初始页，后续使用 `thread/turns/list` 与 `thread/items/list`。按线程、回合及条目身份合并实时事件和分页结果，避免旧页覆盖新活动。命令和 MCP 工具输出可由内核延迟提供，用户点「查看完整结果」时再用 `thread/items/read` 读取指定条目。

流式增量没有偏移和快照版本。未完成条目与历史页重叠时，[对话记录](../AgentApp/Modules/SessionModule/Transcript.cpp)按回合收集条目 ID，用 `thread/items/read` 定向读回，即使文字相同也不靠拼接或文本去重。已收到完成事件的条目优先，迟到快照不得覆盖终态。读回缺项或身份不符时保留待核内容，提示等待条目完成。

[历史操作](../AgentApp/Modules/SessionModule/HistoryActions.cpp)根据原生状态、项目和待处理请求统一判定可用操作，提交前复核。搜索和归档列表限定项目 ID，其他操作调用 `thread/archive`、`thread/unarchive`、`thread/fork` 和 `thread/compact/start`。分支按只读创建。`forkedFromId` 表示历史来源，不参与 Agent 树挂接。

阅读标记取自 `thread/list.readStates`、`thread/read.readState` 和 `thread/readState/changed`。工作台只为已有原生修订的持久根提供标记操作，向 `thread/readState/update` 传用户看到的 `expectedRevision`。修订是不可排序的标识。晚到查询不能覆盖较新的通知，冲突后使用内核返回的最新修订，缺少可用修订时重新读取，等用户重新确认。切换页面不会自动写入标记。

标题查找使用项目范围的 `thread/list`。正文使用 `thread/searchOccurrences`，它只按线程查询。客户端先核对项目根和线程归属，按原生游标读取可见用户消息及助手回复，保留命中片段、回合和条目 ID。每批最多 64 页或 100 条命中。线程归属无法核实时跳过并计入页数，明确提示结果不完整。继续搜索时，会话层核对项目、列表代次和关键词，重查当前根的归属，接续原生游标及未查线程。界面回传当前查询的原始命中行。会话层复核命中标识、项目、线程与游标，用原生回合和条目查询定位正文。

[运行控制](../AgentApp/Modules/SessionModule/NativeControls.cpp)先核实所选根会话，使用 `thread/backgroundTerminals/list` 查询该线程的后台终端。单项终止同时核对进程和条目标识，再调用 `thread/backgroundTerminals/terminate`。清理全部终端须单独明确确认，使用 `thread/backgroundTerminals/clean`。这些操作不枚举操作系统进程。更多候选能力见[原生扩展能力评估](AgentApp原生扩展能力评估.md)。

### 原生协作与消息板

[多代理指引](../codex_source/codex-rs/core/src/session/multi_agents.rs)按生效的角色、委派策略和实际工具提供，保留自定义指令。模型评估并行收益和依赖，交给子代理的独立任务须包含必要上下文。复核时提供原始证据，有条件时用确定性工具核算。补充工作优先复用原代理，收齐必要结果后整合。委派、收信与后续动作由 Codex 处理。

[消息板](../AgentApp/Views/SessionUI/BoardPage.cpp)限已加载且权限确认的当前根会话树。客户端通过 `thread/messageBoard/read` 传入 `threadId`、`operation` 和原生 `arguments`，只读 `result`，不为查询恢复线程。五项查询为 `get_channels`、`list_threads`、`search_posts`、`read_thread`、`read_post`。列表按 `next_cursor` 翻页。`read_thread` 以讨论的 `thread_id` 取主题与回复，`text_preview` 可能截断。`read_post` 固定帖子 `message_id`，将 `next_offset_chars` 作为下次 `offset_chars`，读到 `n_chars` 为止。

内核的[讨论工具集](../codex_source/codex-rs/message-board/src/tools/selection.rs)还包括 `create_channel`、`subscribe`、`unsubscribe`、`post`，共九项。代理按当前角色实际可用的工具操作。长篇或需复用的成果可以发帖并传递 `message_id`。通知、引用和代理消息只提供协作信息，不能授予额外权限或证明验收通过。

### Hook 信任与检查证据

[Hook 清单](../AgentApp/Modules/SessionModule/SessionHooks.cpp)通过 `hooks/list` 查询已加载会话或当前项目目录。用户选定一个已启用、非托管且待信任或有变更的版本，客户端重新核实来源、标识和摘要，再用 `config/batchWrite` 更新 Codex 用户配置中的 `hooks.state`，重载并回读。信任可能影响其他会话。命令 Hook 可能在模型沙箱之外运行。

运行记录取自当前连接的 `hook/started` 和 `hook/completed`。断线后不从清单推断执行结果。历史中的 `hookPrompt` 只显示片段数量，隐藏正文。[资源技能](../AgentApp/Tools/Skills/asset-engineering/SKILL.md)按用户指定的项目、根会话及文件生成可供审阅的配置。检查结论仅覆盖实际核实的文件、版本和检查项。目标完成、Hook 结束或格式通过均不能单独证明业务验收通过。

### 文件与工具

普通命令、文件操作、沙箱和审批属于内核。用户可以指定目标文件路径。客户端不设固定输出目录、虚拟前缀、强制新建、分段发布、工单交付或签收规则。文件能否创建或修改取决于实际工具、工作区和权限。用户以前保存在任意目录的文件仍归用户所有。

[REA](../AgentApp/Tools/REA/README.md) 按数据来源接入。

- 受控工具使用[统一运行包声明](../AgentApp/Tools/Skills/dotnet-engineering/scripts/ReaRuntime.def)，安装、工程技能和宿主校验同一份配套版本、位置与摘要。校验失败不能改用环境中的替代程序。
- 适配器通过原生 `mcp_servers.rea` 注册受控 stdio 服务。默认向获授权的普通 Agent 提供 `rea_inspect` 和[三项指南](../AgentApp/Modules/Shared/ReaGuidance.h)，无需加载技能。缺少[配套 REA 运行包](../AgentApp/Modules/Shared/ReaRuntime.h)时普通会话仍可使用。
- 会话中的 REA MCP 状态来自当前线程的 `mcpServer/startupStatus/updated` 和 `mcpServerStatus/list`。适配器核对服务和实际工具清单，丢弃旧连接的迟到回执。线程尚未核对时单独标示。本地预览和工程技能各自检查所需依赖。
- [官方目录](../AgentApp/Tools/REA/Service/ReaInspect.h)读取[宿主平台映射](../AgentApp/Modules/Shared/ReaHosts.def)。[生成脚本](../AgentApp/Modules/ToolRunModule/rea_hosts.mjs)从锁定 REA 的平台元数据导出映射，验证时重新生成并对照。工作台的工具下拉取[平台与入口说明](../AgentApp/Modules/Shared/ReaCatalogLabels.h)中 `hostSupported(id)` 与 `ReaViews::officialEntry(id)` 的交集。Windows 下 `inventory` 空查询显示 265 项，`platform_hidden=20`。完整目录 `all:` 显示 285 项，仅本地预览 `available:` 显示 64 项，后两者隐藏数均为零。筛选不改变 `official_tools=285`、`official_groups=19` 和 `available_views=16`。PE 导入表、原生导出表和 PE 资源清单统一通过 `inspect_pe_imports`、`inspect_native_exports` 和 `inspect_pe_resources` 查询。
- 返回摘要和受限的当前页，后续页使用 `next_offset`。等价分析复用以项目、会话、操作和输入快照一致为前提，不能跨授权范围使用证据。当前页的行数不能代替原生报告的分析范围。
- `capabilities[id]` 的 `host_supported` 只描述平台匹配，`callable` 表示能否直接预览。`channel` 标出 `preview`、`native-mcp`、`skill` 或 `index`，`scope` 和 `description` 说明适用范围。非预览状态包括 `platform-unavailable`、`native-mcp-only`、`skill-only` 和 `index-only`。工程技能对应 21 项官方能力，包括 `trace_web_module_imports` 和 `decode_interface_builder`。列入目录不会授予执行权限。
- [原生注册](../AgentApp/Modules/CodexAdapterModule/NativeMcp.h)绑定已核实的根会话和项目，后代由内核继承相应配置。宿主仅向本次 [REA MCP 前端](../AgentApp/Tools/REA/Mcp/server.mjs)提供私有连接和授权。指南由前端调用配套 REA 接口。`rea_inspect` 与手动预览共用执行服务，服务复核项目和文件，工具参数不能指定其他项目或会话。预览无需模型或已加载会话，项目内容始终按不可信数据展示。
- 调用和取消遵循协商后的 MCP 能力。普通调用在原请求上返回结果。复用连接时，各调用只在所属连接租约的范围内操作，释放租约会取消本租约中的未完成工作。双方协商 Tasks 扩展后，前端在同一连接和调用身份下提供任务状态、结果和取消，客户端不补发调用。
- 执行服务和工程技能共用[配套 MCP 客户端](../AgentApp/Tools/Skills/dotnet-engineering/scripts/rea_mcp.mjs)，通过 SDK 内存传输调用 REA。REA 管理证据标识和工具执行。普通预览不给予工程后端的启动权限。
- 查询分析详情和应用图时，工具在同一个 REA 会话内生成来源记录，再以 REA 返回的标识查询。托管图使用程序集、成员和互操作声明三种来源。[查询定义](../AgentApp/Modules/Interface/ReaViews.h)限定来源、可用筛选条件和可展示字段。执行服务按项目及原生线程或独立预览窗口隔离结果，每次重新核对输入。服务实例和文件快照只供短时复用，不保存独立证据库。
- 两个 .NET 资料操作沿用 `rea_inspect` 的双文件输入。`path` 是托管程序集，`other` 是项目内的 JSON 资料。原生接口核对使用本次 `inspect_managed_native_boundaries` 返回的声明和外部完整观察记录。重建导入使用本次 `inspect_managed_members` 返回的成员记录和外部工具输出。托管侧引用由当前 REA 服务提供，不能从资料文件指定。REA 负责证据校验、判定覆盖范围、匹配方法及标注推断。工具回执只保留核对所需的摘要和计数，不把资料正文写进会话。
- Flutter 构建摘要和 Dart AOT 声明使用 REA 自己的 APK 临时副本。这两项操作各自使用隔离目录，只允许写入其私有子目录。项目文件、输入快照和运行包保持只读。结果保留 REA 的覆盖状态。Dart 快照版本候选数量不用于推算 SDK 发布版本。

[工程技能与工具链](../AgentApp/Tools/Toolchains/README.md)随程序部署。适配器在初始化后用 `skills/extraRoots/set` 注册校验过的技能根。技能发现、加载及命令审批由 Codex 负责。工程脚本调用对应编译器、测试器或格式检查器，独立于 REA 文件预览。技能不会自动安装依赖或在后台发起构建。

[服务调度](../AgentApp/Tools/REA/Service/Dispatcher.h)将轻量目录查询与文件分析分开，按项目、来源和线程分配机会。在 Windows 上，[执行服务](../AgentApp/Tools/REA/Service/Resources.h)与[工程脚本](../AgentApp/Tools/Skills/dotnet-engineering/scripts/backend.py)用同一组本机会话命名事件限制并发。按逻辑处理器、物理内存和当前可用内存决定准入数量。工程脚本等待占用原有时限。每个 REA 子进程或 SDK 会话只占一份资源，关闭后释放。资源占用不授予项目访问权，独立脚本不使用桌面会话的授权。

Windows 工程技能按任务调用受控工具。下列入口需要对应的本机依赖和项目授权。它们不增加会话 MCP 的允许清单。

- [C/C++](../AgentApp/Tools/Skills/cpp-engineering/SKILL.md) 读取选中翻译单元的编译数据库记录，将支持的语言、标准、宏和包含目录交给受控编译器。工程提供的命令行只作为数据。
- [Web](../AgentApp/Tools/Skills/web-engineering/SKILL.md) 调用 TypeScript 编译器做项目检查。[REA Web 入口](../AgentApp/Tools/Skills/web-engineering/scripts/rea_web.py) 将 WASM 检查与接口比较交给带 WABT 的 REA，处理选定的 JS、ASAR、源码图和已有的页面记录。只解析静态输入。保留 REA 返回的局部覆盖和未知项。
- 离线模块导入使用 REA 的 `trace_web_module_imports`。按导出清单核对脚本序号、相对位置、字节数和 SHA-256，按需提供导入方 URL、本地 import map 和基准 URL。字面量解析使用[部署时校验](../AgentApp/Tools/Toolchains/deploy.py)的 `EngineeringTools/chromium/chrome-headless-shell.exe`，随 Playwright Core 1.65.1 锁定 Win64 159.0.8154.6。核对返回的解析器、可执行文件与请求记录。浏览器仅处理隔离的解析页面，不执行项目脚本、不接入用户浏览器或访问外部目标。非字面量保留未解状态。
- [资源](../AgentApp/Tools/Skills/asset-engineering/SKILL.md) 使用 Khronos 验证器检查 glTF 及项目内依赖，按架构部署 DXC。[平台资料入口](../AgentApp/Tools/Skills/asset-engineering/scripts/platforms.py) 对 APK 使用 REA 锁定的 JADX，另行核对 Apktool 版本。支持 Apple 界面资料和独立 SQLite 文件的结构统计。单独检查 plist 和资源目录依赖 macOS 系统工具，Windows 提示缺项。

Windows 上的 [.NET 工程技能](../AgentApp/Tools/Skills/dotnet-engineering/SKILL.md) 将静态核对和编译分开。

- [原生资料准备](../AgentApp/Tools/Skills/dotnet-engineering/scripts/native.py) 使用配套 REA 和[独立安装的 Windows 后端](../AgentApp/Tools/REA/WindowsBackend.md)。保留官方操作类型和原始证据，复用 `verify_managed_native_boundaries` 的分类。资料生产不扩大工作台的 MCP 允许清单。
- [批量准备](../AgentApp/Tools/Skills/dotnet-engineering/scripts/batch.py) 按程序集和 DLL 配对，合并同地址的导出别名，按记录数及文档实际字节数分批。索引保留输入与文档摘要、导出序号、每批独立的 REA 标识和未决项。跨批的声明范围可能重叠，不能累加核实数量。
- 单工程的多目标构建分别检查框架、产物和诊断。两份托管 DLL 的严格公开 API 对比使用微软 ApiCompat。成员和 IL 视图只展示资料差异。
- [工程重建与验证](../AgentApp/Tools/Skills/dotnet-engineering/scripts/rebuild.py) 由 ILSpyCmd 生成 C# 工程。经确认的 SDK 工程由微软工具离线还原和编译。验证使用独立输入和新建输出，避免把先前的产物计为本次成功。外部工具的诊断按阶段、编号和数量返回。完整方法重建记录仍由原有 REA 导入入口核对。
- [多程序集验证](../AgentApp/Tools/Skills/dotnet-engineering/scripts/multi.py) 按 REA 元数据建立项目引用，核对 MSBuild 解析的依赖和产物资源。编译器保留属性仅在有对应来源证据时由 Roslyn 在临时副本中处理。各工程独立报告编译诊断、阻塞原因和原件与产物的公钥状态。
- [证据核对](../AgentApp/Tools/REA/ManagedEvidence.md) 使用 REA 证据包、比较、未知项核查和重建验证。事项清单和覆盖核对通过官方 CLI 读取文件，避免扩大 MCP 输入限制。保留官方对每个声明的判定，不从编译结果推导等价性。

### 模型与数据

计划步骤来自 `turn/plan/updated`，每条通知描述该回合的完整计划。切换计划模式时另核对 `collaborationMode` 的实际模式和模型。审批人取自原生 `approvalsReviewer`，未核实时不猜测。模型重路由只采信当前线程、当前回合的 `model/rerouted`，保留实际的来源模型、目标模型和原因，不能据此改写用户保存的默认模型。
会话和适配器共用[权限映射](../AgentApp/Modules/Shared/NativePermissions.h)、[服务身份](../AgentApp/Modules/Shared/NativeProvider.h)和[原生错误分类](../AgentApp/Modules/Shared/NativeErrors.h)。权限以线程返回的实际沙箱和审批设置为准。工作区可写还要核对项目绝对目录、可写根、网络和临时目录策略。普通发送沿用有效设置，避免从界面标签重建时丢失原有限制。`permissionProfile/list` 只能列出可选择的配置。用户明确选择命名配置时按项目核对原生许可目录，使用 `permissions` 传递原始配置 ID。会话偏好中的 `customAccess` 记录该 ID、线程授权摘要及实际沙箱摘要。自动恢复时只核对内核保存的配置，不传权限覆盖值。ID、项目、模型、有效范围或审批人无法确认时禁止沿用授权。工作台读取实际沙箱的网络设置。设置更新的空回复无法单独证明权限已生效。若实际设置未能核实，结束等待，禁止输入并提示重新打开核对。

设置请求已受理却缺少 `thread/settings/updated` 时，超时只触发核验。仅对本次连接已核实加载、空闲且可直接输入的项目根线程，先用 `thread/read` 复核身份和状态，再用 `thread/queue/list` 确认队列为空。条件持续满足时才用仅含 `threadId`、`excludeTurns` 的 `thread/resume` 读取实际设置，不附加模型、权限或目录覆盖。不得为核实设置而唤醒冷线程或消费待发项。

服务目录和线程共用公开定义。当前配套内核的 `modelProvider/config/write` 无法一次指定客户端的稳定服务标识、凭据和窗口设置。错误按 `codexErrorInfo`、服务与配置错误的结构化类型、RPC 错误码和 HTTP 状态分类，未知类别显示安全的通用提示，不回显服务原文。

[服务配置](../AgentApp/Modules/Shared/NativeProvider.h)使用配套内核的 Responses provider。客户端没有模型 HTTP 中继，不执行工具重选、请求预算拦截、按错误文案重试或宿主侧压缩。用量以原生事件为准。旧开发版的费用上限不再生效，使用有费用的服务前应核对服务端限额。

[原生服务目录](../AgentApp/Modules/ProjectModule/NativeCatalog.h)先读 `modelProvider/list`。服务标识由配置 ID 和地址生成，缺项用 `config/batchWrite` 写入公开定义。首次注册或用户指定默认服务时，通过 `modelProvider/default/set` 设置并回读。重连以核实的原生默认项为准，缺失或冲突时不自动使用第一项，仍允许明确选择已核实的其他服务。Windows 凭据由 DPAPI 保护，仅在本机私有 RPC 中提供给相应服务。使用密钥的远端服务须经 HTTPS 连接。

服务身份核对包含服务标识、凭据与上下文窗口，模型核对还包含模型 ID。只有同一配置的模型 ID 改变且会话空闲、队列已核空时，才能在原线程更新模型。完全访问与原模型绑定，换模型前先撤销并确认只读。变更后的设置需核对项目、服务、模型和实际权限，未通过时阻止继续发送。

工作台按用户操作请求 `model/list`，默认服务的图像生成和联网搜索能力来自 `modelProvider/capabilities/read`。内核也可能在后台刷新默认服务的模型目录。服务失败时，工作台依据原生错误类型、状态码和重试事件显示提示，隐藏服务错误原文。内核仍可能记录服务返回的内容，服务端应避免回显凭据。

正式宿主和测试宿主使用不同的运行配置入口。运行包由主仓锁定的子模块提交、Cargo 构建记录和文件摘要共同验证。正式宿主不从系统 PATH 查找替代内核。配套内核的插件市场会自动发起网络同步，当前关闭该功能。AgentApp 自身的 Qt 模块和 受控 REA MCP 服务仍可用。参见[运行包流程](../AgentApp/Tools/Codex/README.md)。

### 验收边界

Windows 新工作树先按[准备工具](../AgentApp/Tools/Toolchains/prepare_windows.py)的只读检查结果核对目标架构、Foundation、Qt、锁定的 Codex 源码或配套 Release 包、REA 和后端。仅在明确授权下获取缺项。准备后用相同工具位置离线复查。Visual Studio 及命令行共用 [CMake 预设](../AgentApp/CMakePresets.json)。配置选 `windows-arm64` 或 `windows-x64`，构建和测试选对应的 `windows-arm64-release` 或 `windows-x64-release`。两套预设默认都写入 `AgentApp/build`，同一棵构建树只使用一种架构。

测试注册见 [Tests/CMakeLists.txt](../AgentApp/Tests/CMakeLists.txt)。协议替身测试验证可控的界面与异常事件，实核用例运行配套程序并使用隔离项目和本机模拟 Responses 服务。区分直接内核测试、完整客户端实核测试和真实在线服务验证。发布前核查测试清单、跳过项、插件目录、运行包摘要以及同提交不同包的识别结果。
